"""blitzb64: High-speed multithreaded SIMD C++ Base64 & File Conversion Library."""

from __future__ import annotations

import os
from collections.abc import Iterable, Iterator
from typing import overload

from ._blitzb64 import (
    b64_bytes_to_file as _c_b64_bytes_to_file,
    b64decode as _c_b64decode,
    b64encode,
    base64_to_file as _c_base64_to_file,
    file_to_b64_bytes,
    file_to_base64 as _c_file_to_base64,
    resource_stats,
    set_limits,
    simd_info,
)

__version__ = "0.1.6"
__all__ = [
    "file_to_base64",
    "base64_to_file",
]

PathLike = str | bytes | os.PathLike[str] | os.PathLike[bytes]

_IDENTITY_256 = bytes(range(256))
_STD_ALPHABET = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/="
_URL_ALPHABET = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_="
_STD_DELETE = bytes(b for b in range(256) if b not in _STD_ALPHABET)
_URL_DELETE = bytes(b for b in range(256) if b not in _URL_ALPHABET)


def _coerce_b64_input(data: bytes | bytearray | memoryview | str) -> bytes | bytearray | memoryview:
    if isinstance(data, str):
        return data.encode("ascii")
    return data


def _to_bytes(data: bytes | bytearray | memoryview | str) -> bytes:
    if isinstance(data, bytes):
        return data
    if isinstance(data, str):
        return data.encode("ascii")
    return bytes(data)


@overload
def file_to_base64(
    src_path: PathLike,
    dst_path: PathLike,
    *,
    urlsafe: bool = False,
    threads: int = 0,
    as_text: bool = True,
) -> int: ...


@overload
def file_to_base64(
    src_path: PathLike,
    dst_path: None = None,
    *,
    urlsafe: bool = False,
    threads: int = 0,
    as_text: bool = True,
) -> str | bytes: ...


def file_to_base64(
    src_path: PathLike,
    dst_path: PathLike | None = None,
    *,
    urlsafe: bool = False,
    threads: int = 0,
    as_text: bool = True,
) -> int | str | bytes:
    """Convert ``src_path`` to Base64.

    - If ``dst_path`` is provided, writes Base64 directly to ``dst_path`` on disk
      and returns the number of Base64 bytes written (``int``).
    - If ``dst_path`` is omitted (``None``), does not write a ``.b64`` file and
      instead returns the Base64 value (``str`` when ``as_text=True``, or
      ``bytes`` when ``as_text=False``) so it can be printed or passed directly
      to other Python functions.
    """
    if dst_path is not None:
        return _c_file_to_base64(src_path, dst_path, urlsafe=urlsafe, threads=threads)
    raw_b64 = file_to_b64_bytes(src_path, urlsafe=urlsafe, threads=threads)
    return raw_b64.decode("ascii") if as_text else raw_b64


def _looks_like_existing_file(val: str) -> bool:
    if len(val) > 4096 or "\n" in val or "\r" in val:
        return False
    if any(ch in val for ch in "./\\:"):
        return os.path.exists(val)
    return False


def base64_to_file(
    b64_data: str | bytes | bytearray | memoryview | os.PathLike[str] | os.PathLike[bytes],
    dst_path: PathLike,
    *,
    urlsafe: bool = False,
    validate: bool = True,
    ignore_whitespace: bool = False,
    threads: int = 0,
) -> int:
    """Decode a Base64 string (or Base64 bytes / `.b64` file path) into ``dst_path``.

    Primary usage:
        ``blitzb64.base64_to_file(b64_string, "output.jpg")``

    Returns the number of decoded bytes written to ``dst_path``.
    """
    if isinstance(b64_data, os.PathLike) or (isinstance(b64_data, str) and _looks_like_existing_file(b64_data)):
        return _c_base64_to_file(
            b64_data,
            dst_path,
            urlsafe=urlsafe,
            validate=validate,
            ignore_whitespace=ignore_whitespace,
            threads=threads,
        )
    return _c_b64_bytes_to_file(
        _coerce_b64_input(b64_data),
        dst_path,
        urlsafe=urlsafe,
        validate=validate,
        ignore_whitespace=ignore_whitespace,
        threads=threads,
    )


def file_to_b64_str(
    src_path: PathLike,
    *,
    urlsafe: bool = False,
    threads: int = 0,
) -> str:
    """Read and Base64-encode ``src_path`` directly into an ASCII ``str``."""
    return file_to_b64_bytes(src_path, urlsafe=urlsafe, threads=threads).decode("ascii")


def iter_file_to_base64(
    src_path: PathLike,
    *,
    chunk_bytes: int = 3 * 1024 * 1024,
    urlsafe: bool = False,
    as_text: bool = True,
    threads: int = 0,
) -> Iterator[str | bytes]:
    """Stream Base64 chunks from ``src_path`` with bounded O(1) memory footprint.

    Reads ``src_path`` in aligned multiples of 3 bytes (default 3 MiB -> 4 MiB
    Base64 chunks), emitting zero mid-stream ``=`` padding so concatenated output
    matches encoding the whole file at once.
    """
    if chunk_bytes < 3:
        raise ValueError("chunk_bytes must be >= 3")
    aligned_chunk = (chunk_bytes // 3) * 3

    with open(src_path, "rb") as f:
        while True:
            raw = f.read(aligned_chunk)
            if not raw:
                break
            enc = b64encode(raw, urlsafe=urlsafe, threads=threads)
            yield enc.decode("ascii") if as_text else enc


def b64_stream_to_file(
    chunks: Iterable[bytes | bytearray | memoryview | str],
    dst_path: PathLike,
    *,
    urlsafe: bool = False,
    validate: bool = True,
    ignore_whitespace: bool = False,
    threads: int = 0,
) -> int:
    """Decode an iterable of Base64 chunks directly to ``dst_path`` in O(1) memory.

    Safely carries unaligned chunk tails across arbitrary chunk boundaries and
    deletes incomplete output if an error or invalid Base64 input occurs.
    """
    dst_fs = os.fspath(dst_path)
    total_written = 0
    strict_mode = validate and not ignore_whitespace
    delete_tbl = _URL_DELETE if urlsafe else _STD_DELETE

    try:
        with open(dst_fs, "wb") as out_f:
            carry = b""
            saw_pad = False

            for chunk in chunks:
                raw = _to_bytes(chunk)
                if not raw:
                    continue
                if saw_pad:
                    if strict_mode:
                        raise ValueError("Unexpected Base64 data after '=' padding")
                    continue

                if strict_mode:
                    buf = carry + raw if carry else raw
                    aligned_len = (len(buf) // 4) * 4
                    carry = buf[aligned_len:]
                    if aligned_len > 0:
                        aligned = buf[:aligned_len]
                        dec = _c_b64decode(aligned, urlsafe=urlsafe, validate=True, threads=threads)
                        if aligned.endswith(b"="):
                            if carry:
                                raise ValueError("Unexpected Base64 data after '=' padding")
                            saw_pad = True
                        if dec:
                            out_f.write(dec)
                            total_written += len(dec)
                else:
                    cleaned = raw.translate(_IDENTITY_256, delete_tbl)
                    if b"=" in cleaned:
                        cleaned, _ = cleaned.split(b"=", 1)
                        saw_pad = True
                    buf = carry + cleaned if carry else cleaned
                    aligned_len = (len(buf) // 4) * 4
                    carry = buf[aligned_len:]
                    if aligned_len > 0:
                        dec = _c_b64decode(buf[:aligned_len], urlsafe=urlsafe, validate=False, threads=threads)
                        if dec:
                            out_f.write(dec)
                            total_written += len(dec)

            if carry:
                if strict_mode:
                    # Remainder of length 1..3 is invalid strict Base64
                    _c_b64decode(carry, urlsafe=urlsafe, validate=True, threads=1)
                elif len(carry) >= 2:
                    padded = carry + (b"=" * (4 - len(carry)))
                    dec = _c_b64decode(padded, urlsafe=urlsafe, validate=False, threads=1)
                    if dec:
                        out_f.write(dec)
                        total_written += len(dec)
    except Exception:
        try:
            if os.path.exists(dst_fs):
                os.unlink(dst_fs)
        except OSError:
            pass
        raise

    return total_written


def b64_bytes_to_file(
    data: bytes | bytearray | memoryview | str,
    dst_path: PathLike,
    *,
    urlsafe: bool = False,
    validate: bool = True,
    ignore_whitespace: bool = False,
    threads: int = 0,
) -> int:
    """Decode Base64 ``bytes``-like object or ASCII ``str`` directly into ``dst_path``."""
    return _c_b64_bytes_to_file(
        _coerce_b64_input(data),
        dst_path,
        urlsafe=urlsafe,
        validate=validate,
        ignore_whitespace=ignore_whitespace,
        threads=threads,
    )


def b64_str_to_file(
    data: str | bytes | bytearray | memoryview,
    dst_path: PathLike,
    *,
    urlsafe: bool = False,
    validate: bool = True,
    ignore_whitespace: bool = False,
    threads: int = 0,
) -> int:
    """Decode a Base64 ``str`` (or bytes-like object) directly into ``dst_path``."""
    return b64_bytes_to_file(
        data,
        dst_path,
        urlsafe=urlsafe,
        validate=validate,
        ignore_whitespace=ignore_whitespace,
        threads=threads,
    )


def b64encode_str(
    data: bytes | bytearray | memoryview,
    *,
    urlsafe: bool = False,
    threads: int = 0,
) -> str:
    """Encode bytes-like object to a printable Base64 ASCII ``str``."""
    return b64encode(data, urlsafe=urlsafe, threads=threads).decode("ascii")


def b64decode(
    data: bytes | bytearray | memoryview | str,
    *,
    urlsafe: bool = False,
    validate: bool = True,
    threads: int = 0,
) -> bytes:
    """Decode Base64 bytes-like object or ASCII str to bytes."""
    return _c_b64decode(_coerce_b64_input(data), urlsafe=urlsafe, validate=validate, threads=threads)


def standard_b64encode(data: bytes | bytearray | memoryview, *, threads: int = 0) -> bytes:
    """Encode bytes-like object using standard Base64 alphabet."""
    return b64encode(data, urlsafe=False, threads=threads)


def standard_b64decode(data: bytes | bytearray | memoryview | str, *, threads: int = 0) -> bytes:
    """Decode bytes-like object or ASCII str using standard Base64 alphabet."""
    return b64decode(data, urlsafe=False, validate=False, threads=threads)


def urlsafe_b64encode(data: bytes | bytearray | memoryview, *, threads: int = 0) -> bytes:
    """Encode bytes-like object using URL-safe Base64 alphabet."""
    return b64encode(data, urlsafe=True, threads=threads)


def urlsafe_b64decode(data: bytes | bytearray | memoryview | str, *, threads: int = 0) -> bytes:
    """Decode bytes-like object or ASCII str using URL-safe Base64 alphabet."""
    return b64decode(data, urlsafe=True, validate=False, threads=threads)
