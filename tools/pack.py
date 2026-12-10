"""Build Proper Horse Controls and pack it for release.

Writes build/ProperHorseControls-<version>.zip containing ProperHorseControls/ with ProperHorseControls.asi,
ProperHorseControls.ini, LICENSE and THIRD_PARTY_NOTICES.txt, with Logging=0 in the packed ini whatever src/ has.
The version is kVersion in src/HorseSteer/HorseSteer.cpp.

Builds with the cmake bundled with the newest Visual Studio that has the C++ tools, found with vswhere.

Usage: python tools/pack.py
"""

import re
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src" / "HorseSteer"
BUILD = ROOT / "build" / "HorseSteer"
NAME = "ProperHorseControls"
VSWHERE = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
# CMake generator name for each Visual Studio major version.
GENERATORS = {"17": "Visual Studio 17 2022", "18": "Visual Studio 18 2026"}


def run(*args: str) -> None:
    print(">", " ".join(args), flush=True)
    subprocess.run(args, cwd=ROOT, check=True)


def find_toolchain() -> tuple[str, str]:
    """Return the cmake bundled with the newest Visual Studio that has the C++ tools, and its generator name."""
    def query(prop: str) -> str:
        args = [str(VSWHERE), "-latest", "-products", "*", "-requires",
                "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", prop]
        return subprocess.run(args, check=True, capture_output=True, text=True).stdout.strip()

    path, version = query("installationPath"), query("installationVersion")
    if not path:
        sys.exit("no Visual Studio with the C++ tools found")
    generator = GENERATORS.get(version.split(".")[0])
    if not generator:
        sys.exit(f"no CMake generator known for Visual Studio {version}; add it to GENERATORS")
    cmake = Path(path) / "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
    if not cmake.is_file():
        sys.exit(f"cmake not found at {cmake}; install the Visual Studio component 'C++ CMake tools for Windows'")
    return str(cmake), generator


def read_version() -> str:
    match = re.search(r'kVersion\s*=\s*"([^"]+)"', (SRC / "HorseSteer.cpp").read_text(encoding="utf-8"))
    if not match:
        sys.exit("kVersion not found in HorseSteer.cpp")
    return match.group(1)


def release_ini() -> str:
    """Return the source ini's text with Logging set to 0."""
    text = (SRC / f"{NAME}.ini").read_text(encoding="utf-8")
    text, count = re.subn(r"(?m)^Logging=\d+", "Logging=0", text)
    if count != 1:
        sys.exit(f"expected one Logging= line in {NAME}.ini, found {count}")
    return text


def main() -> None:
    cmake, generator = find_toolchain()
    run(cmake, "-S", str(SRC), "-B", str(BUILD), "-G", generator, "-A", "x64")
    run(cmake, "--build", str(BUILD), "--config", "Release")

    asi = BUILD / "Release" / f"{NAME}.asi"
    if not asi.is_file():
        sys.exit(f"build output missing: {asi}")

    version = read_version()
    out = ROOT / "build" / f"{NAME}-{version}.zip"
    out.unlink(missing_ok=True)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.write(asi, f"{NAME}/{NAME}.asi")
        zf.writestr(f"{NAME}/{NAME}.ini", release_ini())
        zf.write(ROOT / "LICENSE", f"{NAME}/LICENSE")
        zf.write(ROOT / "THIRD_PARTY_NOTICES.txt", f"{NAME}/THIRD_PARTY_NOTICES.txt")

    print(f"\nCreated {out}")
    with zipfile.ZipFile(out) as zf:
        for info in zf.infolist():
            print(f"  {info.filename}  {info.file_size} bytes")


if __name__ == "__main__":
    main()
