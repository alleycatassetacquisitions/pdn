# Generate nanopb C sources from lib/<name>/proto/*.proto, for every lib that has one.
#
# Prerequisites (one-time, host-only):
#   pip install grpcio-tools
#
# Usage (from repo root):
#   python scripts/generate_proto.py
#
# Output, per lib:
#   lib/<name>/src/<proto>.pb.c
#   lib/<name>/include/<name>/<proto>.pb.h
#
# Re-run after any change to a lib's proto/*.proto or *.options.
# Commit the generated files alongside the schema changes.

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def projectRoot() -> Path:
    return Path(__file__).resolve().parent.parent


def findNanopbGenerator(root: Path) -> Path:
    """Locate nanopb_generator.py inside .pio/libdeps (any env will do)."""
    pattern = ".pio/libdeps/*/Nanopb/generator/nanopb_generator.py"
    candidates = sorted(root.glob(pattern))
    if not candidates:
        raise FileNotFoundError(
            "nanopb_generator.py not found. Run 'pio run -e esp32-s3_pdn_release' "
            "first to populate .pio/libdeps."
        )
    return candidates[0]


def generate(protoFile: Path, optionsFile: Path | None, generatorScript: Path,
             outSrcDir: Path, outIncludeDir: Path, includePrefix: str) -> None:
    with tempfile.TemporaryDirectory() as tmpStr:
        tmpDir = Path(tmpStr)

        # Copy options file next to the proto so the generator finds it by name.
        if optionsFile and optionsFile.is_file():
            shutil.copy(optionsFile, tmpDir / optionsFile.name)

        cmd = [
            sys.executable,
            str(generatorScript),
            "--output-dir", str(tmpDir),
            "--proto-path", str(protoFile.parent),
            protoFile.name,
        ]

        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            print(result.stdout)
            print(result.stderr, file=sys.stderr)
            raise RuntimeError(f"nanopb_generator failed for {protoFile.name}")

        stem = protoFile.stem
        pbC = tmpDir / f"{stem}.pb.c"
        pbH = tmpDir / f"{stem}.pb.h"

        if not pbC.is_file() or not pbH.is_file():
            raise RuntimeError(
                f"Expected {stem}.pb.c and {stem}.pb.h but generator output was: "
                + ", ".join(p.name for p in tmpDir.iterdir())
            )

        outSrcDir.mkdir(parents=True, exist_ok=True)
        outIncludeDir.mkdir(parents=True, exist_ok=True)

        # Rewrite the flat include in .pb.c to the namespaced header path so
        # that external consumers can find it via the standard include/ directory.
        stem = pbC.stem.replace(".pb", "")
        pbCText = pbC.read_text(encoding="utf-8")
        pbCText = pbCText.replace(
            f'#include "{stem}.pb.h"',
            f'#include "{includePrefix}/{stem}.pb.h"',
        )
        (outSrcDir / pbC.name).write_text(pbCText, encoding="utf-8", newline="\n")
        shutil.copy(pbH, outIncludeDir / pbH.name)

        relSrc = outSrcDir.relative_to(outSrcDir.parent.parent.parent)
        relInc = outIncludeDir.relative_to(outIncludeDir.parent.parent.parent)
        print(f"  {relSrc}/{pbC.name}")
        print(f"  {relInc}/{pbH.name}")


def main() -> int:
    root = projectRoot()
    generator = findNanopbGenerator(root)

    protoDirs = sorted(p for p in (root / "lib").glob("*/proto") if any(p.glob("*.proto")))
    if not protoDirs:
        print("No .proto files found in lib/*/proto/", file=sys.stderr)
        return 1

    print(f"Generator: {generator.relative_to(root)}")
    for protoDir in protoDirs:
        libDir = protoDir.parent
        outSrcDir = libDir / "src"
        outIncludeDir = libDir / "include" / libDir.name
        for protoFile in sorted(protoDir.glob("*.proto")):
            optionsFile = protoFile.with_suffix(".options")
            print(f"Generating {libDir.name}/{protoFile.name}...")
            try:
                generate(protoFile, optionsFile, generator, outSrcDir, outIncludeDir, libDir.name)
            except (RuntimeError, FileNotFoundError) as exc:
                print(f"Error: {exc}", file=sys.stderr)
                return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
