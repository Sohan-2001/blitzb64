# Changelog

All notable changes to `blitzb64` are documented in this file.

## [0.1.7] - 2026-12-14
- Added `#define NOMINMAX` before `<windows.h>` for clean MSVC builds (`error C2589` fix).
- Added macOS (`mach/mach.h` `host_statistics64` + `sysctlbyname`) memory availability detection and portable ARM64 NEON table loads.
- Fixed `test_blitzb64.py` module path resolution when executed after `pip install` without an in-place extension.
- Verified all 9 GitHub Actions CI builds & tests (`ubuntu-latest`, `macos-latest`, `windows-latest` across Python 3.10, 3.12, 3.14).

## [0.1.6] - 2026-12-14
- Published open-source repository on GitHub with multi-OS GitHub Actions CI (`ubuntu-latest`, `windows-latest`, `macos-latest`) and Trusted Publisher wheel workflow.
- Added complete PyPI project metadata (`[project.urls]`, `authors`, `maintainers`, MIT classifier, and PEP 561 `py.typed` marker).
- Added `CHANGELOG.md`, `CONTRIBUTING.md`, `SECURITY.md`, and repository badges in `README.md`.

## [0.1.5] - 2026-12-14
- Simplified PyPI documentation to highlight the two primary functions: `file_to_base64(file_path)` (returns Base64 `str`) and `base64_to_file(base64_string, output_path)`.
- Updated `blitzb64.base64_to_file()` to accept a Base64 `str` directly (while remaining backward-compatible with `.b64` file paths).

## [0.1.4] - 2026-12-02
- Added process-wide OS resource governance (`HeavyJobGuard`, `MmapReservationGuard`, and global CPU worker slot budgeting) to prevent OOM and thread exhaustion under high concurrency.
- Added Windows `LowMemoryResourceNotification` / commit checks and Linux cgroup v1/v2, PSI memory pressure, and `posix_fadvise` / `madvise` page-cache hints.

## [0.1.3] - 2026-11-29
- Added optional `dst_path=None` support to `file_to_base64` returning printable Base64 `str`.

## [0.1.2] - 2026-11-29
- Added OS CPU affinity / memory guards, safe two-phase GIL release, same-file `ValueError` checks, and bounded streaming fallbacks.

## [0.1.1] - 2026-11-29
- Shipped universal `cp310-abi3-win_amd64` wheel (Python 3.10–3.14+ with zero C++ compiler required) and runtime SIMD dispatch (`AVX-512 VBMI` / `AVX2` / `SSSE3` / `NEON`).
