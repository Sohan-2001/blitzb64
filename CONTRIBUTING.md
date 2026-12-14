# Contributing to `blitzb64`

Contributions, benchmarks, bug reports, and platform test reports (Windows, Linux, macOS, ARM64) are very welcome!

## Quick Local Setup

```bash
git clone https://github.com/Sohan-2001/blitzb64.git
cd blitzb64
python -m pip install --upgrade pip setuptools wheel build
python setup.py build_ext --inplace
python test_blitzb64.py
```

### Compiler Requirements When Building From Source
- **Windows:** MSVC (`cl.exe`), `clang++` (LLVM-MinGW), or `g++`
- **Linux:** `g++` or `clang++` with C++17 (`-std=c++17`)
- **macOS:** Xcode Command Line Tools (`clang++`)

## Submitting Changes
1. Fork the repository and create a new branch from `main`.
2. Add or update unit tests in `test_blitzb64.py` for any bug fix or feature.
3. Run `python test_blitzb64.py` locally and verify all tests pass.
4. Open a Pull Request describing the change and platform tested.

## Reporting Bugs & Testing Requests
Please open an issue at https://github.com/Sohan-2001/blitzb64/issues with:
- OS, CPU architecture, and Python version (`python -c "import blitzb64; print(blitzb64.simd_info())"`)
- Minimal reproducible snippet and traceback
