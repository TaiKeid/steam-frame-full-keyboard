"""Exercise package selection with conflicting CMake prefixes, without downloading dependencies."""
from pathlib import Path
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


if __name__ == "__main__":
    unittest.main()
