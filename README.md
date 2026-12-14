# blitzb64

[![PyPI version](https://img.shields.io/pypi/v/blitzb64.svg)](https://pypi.org/project/blitzb64/)
[![Python versions](https://img.shields.io/pypi/pyversions/blitzb64.svg)](https://pypi.org/project/blitzb64/)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](https://github.com/Sohan-2001/blitzb64/blob/main/LICENSE)
[![Build & Test](https://github.com/Sohan-2001/blitzb64/actions/workflows/ci.yml/badge.svg)](https://github.com/Sohan-2001/blitzb64/actions/workflows/ci.yml)

**Ultra-fast multithreaded C++ SIMD Python library to convert a file to a Base64 string (`file_to_base64`) and a Base64 string back to a file (`base64_to_file`).**

Open-source repository: **https://github.com/Sohan-2001/blitzb64**

## Installation

```bash
pip install blitzb64
```

> **Requirements:** Python `>=3.10`. On Windows (`x86_64`), a single `cp310-abi3` wheel installs out of the box with no C++ compiler required.

---

## Usage (2 Functions Only)

### 1. File Path → Base64 String (`file_to_base64`)

Pass any file path to `blitzb64.file_to_base64(file_path)`. It reads the file via native C++ SIMD memory mapping and returns the **Base64 `str`** directly so you can print it, store it in a variable, or return it to your own functions/APIs.

```python
import blitzb64

# Convert a file directly into a Base64 string
b64_string = blitzb64.file_to_base64("photo.jpg")

# Print it
print(b64_string[:64])


# Or return / pass it from your own Python function
def get_file_base64(file_path: str) -> str:
    return blitzb64.file_to_base64(file_path)
```

### 2. Base64 String → File (`base64_to_file`)

Pass the **Base64 `str`** and the destination file path to `blitzb64.base64_to_file(base64_string, output_path)`. It decodes the string directly to the output file on disk and returns the number of decoded bytes written (`int`).

```python
import blitzb64

# Convert a Base64 string directly into a file
bytes_written = blitzb64.base64_to_file(b64_string, "restored_photo.jpg")
print(f"Restored {bytes_written:,} bytes")
```

### Complete Round-Trip Example

```python
import blitzb64

# 1. File -> Base64 string
b64_string = blitzb64.file_to_base64("photo.jpg")

# 2. Base64 string -> File
blitzb64.base64_to_file(b64_string, "photo_copy.jpg")
```

---

## Function Summary & Options

| Function | Input | Output |
|---|---|---|
| `blitzb64.file_to_base64(file_path, *, urlsafe=False)` | Path to input file (`str` or `Path`) | Base64 `str` |
| `blitzb64.base64_to_file(base64_string, output_path, *, urlsafe=False, validate=True, ignore_whitespace=False)` | Base64 `str` + output file path (`str` or `Path`) | Decoded bytes written (`int`) |

- **`urlsafe=True`**: use URL-safe Base64 (`-` and `_` instead of `+` and `/`).
- **`ignore_whitespace=True`**: ignore newlines/spaces (e.g., MIME-wrapped Base64 strings).
- **`validate=True`** (default): raises `ValueError` if the Base64 string contains invalid characters or bad length.

---

## Why `blitzb64`?

- **C++17 + Runtime SIMD (`AVX-512 VBMI` / `AVX2` / `SSSE3` / `NEON`):** hardware-accelerated encoding and decoding without Python loops.
- **OS Resource & Memory Guards:** monitors live OS CPU affinity/cgroup limits and available RAM (`GlobalMemoryStatusEx` / `/proc/meminfo`), automatically falling back to bounded streaming windows so concurrent calls stay safe against OOM and thread exhaustion.

## Contributing & Testing

Contributions, benchmarks, and bug reports across Windows, Linux, and macOS are welcome!
- Source Code: https://github.com/Sohan-2001/blitzb64
- Issues & Feedback: https://github.com/Sohan-2001/blitzb64/issues
- Contribution Guide: [CONTRIBUTING.md](https://github.com/Sohan-2001/blitzb64/blob/main/CONTRIBUTING.md)

## License

MIT License — see [LICENSE](https://github.com/Sohan-2001/blitzb64/blob/main/LICENSE).
