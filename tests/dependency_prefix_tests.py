"""Exercise package selection with conflicting CMake prefixes, without downloading dependencies."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DependencyPrefixes(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.build = self.root / "build"

    def configure(self, **options):
        return subprocess.run(["cmake", "-S", str(self.root), "-B", str(self.build),
                               *(f"-D{name}={value}" for name, value in options.items())],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def test_whisper_and_ggml_stay_together(self):
        (self.root / "CMakeLists.txt").write_text(f"""
cmake_minimum_required(VERSION 3.24)
project(prefix_test NONE)
include("{ROOT}/cmake/whisper.cmake")
""")
        # Mimic the pinned package's searches. GGML clears cache entries and
        # uses HINTS, which CMake searches after CMAKE_PREFIX_PATH.
        for name in ("first", "second"):
            lib = self.root / name / "lib"
            config = lib / "cmake/whisper"
            config.mkdir(parents=True)
            for archive in ("whisper", "ggml", "ggml-base", "ggml-cpu"):
                (lib / f"lib{archive}.a").touch()
            (config / "whisper-config-version.cmake").write_text("set(PACKAGE_VERSION_EXACT TRUE)\n")
            (config / "whisper-config.cmake").write_text("""
set(GGML_VERSION 1.0.0)
foreach(name whisper ggml ggml-base ggml-cpu)
    set(var whisper_LIBRARY)
    if(NOT name STREQUAL "whisper")
        string(TOUPPER "${name}" upper)
        string(REPLACE "-" "_" var "${upper}_LIBRARY")
        unset(${var} CACHE)
    endif()
    find_library(${var} ${name} REQUIRED HINTS "${FRAMEKEYBOARD_WHISPER_DIR}/lib")
    if(NOT "${${var}}" STREQUAL "${FRAMEKEYBOARD_WHISPER_DIR}/lib/lib${name}.a")
        message(FATAL_ERROR "Wrong archive: ${${var}}")
    endif()
endforeach()
""")
        first, second = self.root / "first", self.root / "second"
        for wanted, stale in ((first, second), (second, first)):
            result = self.configure(FRAMEKEYBOARD_WHISPER_DIR=wanted, CMAKE_PREFIX_PATH=stale)
            self.assertEqual(result.returncode, 0, result.stdout)
        (second / "lib/libggml-cpu.a").unlink()
        missing = self.configure(FRAMEKEYBOARD_WHISPER_DIR=second, CMAKE_PREFIX_PATH=first)
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("ggml-cpu", missing.stdout)

    def test_disabled_runners_do_not_survive_reconfiguration(self):
        engines = self.build / "engines"
        engines.mkdir(parents=True)
        for name in ("framekeyboard-cohere", "framekeyboard-whisper", "whisper-quantize", "unrelated"):
            (engines / name).touch()
        result = subprocess.run(["cmake", "--preset", "simulator", "-B", str(self.build),
                                 "-DFRAMEKEYBOARD_COHERE_DIR=", "-DFRAMEKEYBOARD_WHISPER_DIR=",
                                 "-DFRAMEKEYBOARD_MODEL_PACK_DIR=", "-DFRAMEKEYBOARD_EXECUTORCH_DIR=",
                                 "-DFRAMEKEYBOARD_MOZC_SERVER="], cwd=ROOT,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertTrue((engines / "unrelated").exists())
        for name in ("framekeyboard-cohere", "framekeyboard-whisper", "whisper-quantize"):
            self.assertFalse((engines / name).exists(), name)

    def test_swipe_package_version(self):
        # Configure the real simulator preset. No cross toolchain or model
        # download is needed to check which prefixes packaging accepts.
        prefix = self.root / "swipe"
        config = prefix / "lib/cmake/ExecuTorch/executorch-config.cmake"
        config.parent.mkdir(parents=True)
        config.touch()
        header = prefix / "include/executorch/runtime/core/version.h"
        header.parent.mkdir(parents=True)
        script = (ROOT / "tools/build-executorch.sh").read_text()
        version = re.search(r"^pinned=[0-9a-f]{40} # v([\d.]+)$", script, re.M)[1]
        command = ["cmake", "--preset", "simulator", "-B", str(self.build),
                   "-DFRAMEKEYBOARD_WHISPER_DIR=", "-DFRAMEKEYBOARD_MODEL_PACK_DIR=",
                   "-DFRAMEKEYBOARD_MOZC_SERVER="]
        for installed in (version, "1.5.1", "missing", None):
            with self.subTest(installed=installed):
                header.unlink(missing_ok=True)
                if installed and installed != "missing":
                    header.write_text(f'#define ET_VERSION "{installed}"\n')
                setting = f"-DFRAMEKEYBOARD_EXECUTORCH_DIR={prefix if installed else ''}"
                result = subprocess.run([*command, setting], cwd=ROOT, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True)
                if installed in (version, None):
                    self.assertEqual(result.returncode, 0, result.stdout)
                else:
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn(f"ExecuTorch {version}", result.stdout)


if __name__ == "__main__":
    unittest.main()
