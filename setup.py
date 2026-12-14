import shutil
import subprocess
import sys
import sysconfig
from pathlib import Path

from setuptools import Extension, find_packages, setup
from setuptools.command.build_ext import build_ext


class PortableBuildExt(build_ext):
    def build_extensions(self):
        if sys.platform == "win32" and self.compiler.compiler_type == "msvc":
            try:
                self.compiler.initialize()
                use_msvc = True
            except Exception:
                use_msvc = False

            if use_msvc:
                for ext in self.extensions:
                    ext.extra_compile_args = ["/O2", "/std:c++17", "/EHsc"]
                super().build_extensions()
                return

            cxx = shutil.which("clang++") or shutil.which("g++")
            if not cxx:
                raise RuntimeError("Neither MSVC (cl.exe) nor clang++/g++ was found to build C++ extension.")

            include_dir = sysconfig.get_path("include")
            lib_dir = Path(sysconfig.get_config_var("LIBDIR") or (Path(sys.base_prefix) / "libs"))
            py_lib = lib_dir / "python3.lib"
            if not py_lib.exists():
                ver = f"{sys.version_info.major}{sys.version_info.minor}"
                py_lib = lib_dir / f"python{ver}.lib"

            for ext in self.extensions:
                out_path = Path(self.get_ext_fullpath(ext.name))
                out_path.parent.mkdir(parents=True, exist_ok=True)
                cmd = [
                    cxx,
                    "-O3",
                    "-std=c++17",
                    "-DPy_LIMITED_API=0x030A0000",
                    "-shared",
                    "-static-libgcc",
                    "-static-libstdc++",
                    f"-I{include_dir}",
                    *ext.sources,
                    str(py_lib),
                    "-o",
                    str(out_path),
                ]
                print("Building extension with:", " ".join(cmd))
                subprocess.check_call(cmd)
            return

        for ext in self.extensions:
            ext.extra_compile_args = ["-O3", "-std=c++17", "-pthread"]
            ext.extra_link_args = ["-pthread"]
        super().build_extensions()


ext = Extension(
    "blitzb64._blitzb64",
    sources=["src/_blitzb64.cpp"],
    py_limited_api=True,
    define_macros=[("Py_LIMITED_API", "0x030A0000")],
    language="c++",
)

setup(
    name="blitzb64",
    version="0.1.6",
    packages=find_packages(),
    package_data={"blitzb64": ["py.typed"]},
    ext_modules=[ext],
    cmdclass={"build_ext": PortableBuildExt},
    options={"bdist_wheel": {"py_limited_api": "cp310"}},
)
