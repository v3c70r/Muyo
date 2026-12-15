#!/usr/bin/env python3
"""Verify an installed `muyo_rg` prefix is the stated package (#298).

`api_docs.py --check` compares CMakeLists.txt's install lists with the canonical header lists in the
source tree (`MODULES` in scripts/api_docs.py). This script checks the *installed* tree instead,
which is what a consumer sees: a `foreach()` that silently skips a header, an extra
`install(DIRECTORY ...)`, or the internal-detail directory coming back would change the package
without changing that source-side check.

It also states the layout the probe relies on: the package files, the three static libraries, the
generated `<muyo_rg/version.h>`, and the Vulkan lookup and usage requirement the exported targets carry
(#73, #338). Run it after `cmake --install`:

    python3 scripts/check_installed_package.py --prefix "$RUNNER_TEMP/muyo-install"

Exit status 0 means each installed module's header directory is exactly its public list, no internal
graph header and no development-only target is installed, the package files and libraries are present,
and `Muyo::muyo_device` still links the `Vulkan::Vulkan` target the config resolves.
"""

from __future__ import annotations

import argparse
import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from api_docs import MODULES, TIER_PUBLIC  # noqa: E402  (the import path is set up just above)

# Kept for callers that imported it from here before the registry existed.
from api_docs import PUBLIC_HEADERS  # noqa: E402,F401


def _check_module(prefix: str, module, errors: list[str]) -> int:
    """Append one error per difference between the installed and the stated surface of `module`.

    Returns the number of public headers when the module is installed; a development-only module has
    to be absent, and returns 0.
    """
    name = os.path.basename(module.header_dir)
    header_dir = os.path.join(prefix, "include", name)
    shown = os.path.relpath(header_dir, prefix)

    if module.tier != TIER_PUBLIC:
        if os.path.exists(header_dir):
            errors.append(f"{shown} exists; `{module.cmake_target}` is a development-only target and is not "
                          "installed")
        return 0

    installed: set[str] = set()
    if not os.path.isdir(header_dir):
        errors.append(f"{shown} is missing; the {module.title} headers are not installed")
    else:
        entries = sorted(os.listdir(header_dir))
        installed = {entry for entry in entries if entry.endswith(".h")}
        non_headers = [entry for entry in entries if not entry.endswith(".h")]
        if non_headers:
            errors.append(f"{shown} contains non-header entries: " + ", ".join(non_headers))

    expected = set(module.public_headers)
    missing = sorted(expected - installed)
    extra = sorted(installed - expected)
    if missing:
        errors.append(f"{shown} omits: " + ", ".join(missing))
    if extra:
        errors.append(f"{shown} installs unclassified headers: " + ", ".join(extra))
    return len(expected)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--prefix", required=True, help="the prefix `cmake --install` wrote to")
    args = parser.parse_args()

    prefix = os.path.abspath(args.prefix)
    errors: list[str] = []

    headers = 0
    modules = 0
    for module in MODULES:
        count = _check_module(prefix, module, errors)
        headers += count
        modules += 1 if count else 0

    detail = os.path.join(prefix, "include", "Muyo", "detail", "RenderGraph")
    if os.path.exists(detail):
        errors.append(
            "include/Muyo/detail/RenderGraph exists; the internal graph headers are not part of the "
            "package (#297, #300)"
        )

    version_header = os.path.join(prefix, "include", "muyo_rg", "version.h")
    if not os.path.isfile(version_header):
        errors.append("include/muyo_rg/version.h is missing; MuyoVersion.h cannot compile without it (#87)")

    # The package files can live under lib/ or lib/<arch>/ depending on GNUInstallDirs, so locate them
    # rather than assuming one layout.
    package_dirs = sorted(glob.glob(os.path.join(prefix, "lib*", "**", "cmake", "muyo_rg"), recursive=True))
    if len(package_dirs) != 1:
        errors.append(
            "expected exactly one lib*/cmake/muyo_rg directory, found: "
            + (", ".join(package_dirs) if package_dirs else "none")
        )
    else:
        package_dir = package_dirs[0]
        for name in ("muyo_rgConfig.cmake", "muyo_rgConfigVersion.cmake", "muyo_rgTargets.cmake"):
            if not os.path.isfile(os.path.join(package_dir, name)):
                errors.append(f"{os.path.relpath(os.path.join(package_dir, name), prefix)} is missing")
        library_dir = os.path.dirname(os.path.dirname(package_dir))
        for name in ("libmuyo_rg.a", "libmuyo_device.a", "libSPIRV-Reflect.a"):
            if not os.path.isfile(os.path.join(library_dir, name)):
                errors.append(f"{os.path.relpath(os.path.join(library_dir, name), prefix)} is missing")
        if os.path.isfile(os.path.join(library_dir, "libmuyo_debug.a")):
            errors.append("libmuyo_debug.a is installed; the development-only target is not exported")

        # #73/#338: the exported device target must name `Vulkan::Vulkan`, which is what carries the
        # Vulkan include directory `find_dependency(Vulkan)` resolved. Dropping either half leaves an
        # installed package whose consumer translation units fall back to a system `<vulkan/vulkan.h>`.
        config_path = os.path.join(package_dir, "muyo_rgConfig.cmake")
        if os.path.isfile(config_path):
            with open(config_path, encoding="utf-8") as handle:
                if "find_dependency(Vulkan)" not in handle.read():
                    errors.append(
                        "muyo_rgConfig.cmake does not call find_dependency(Vulkan); the installed package "
                        "does not resolve Vulkan (#73)"
                    )
        targets_path = os.path.join(package_dir, "muyo_rgTargets.cmake")
        if os.path.isfile(targets_path):
            with open(targets_path, encoding="utf-8") as handle:
                if "Vulkan::Vulkan" not in handle.read():
                    errors.append(
                        "muyo_rgTargets.cmake does not link Vulkan::Vulkan; the installed device target does "
                        "not propagate the Vulkan include directory the package config resolved (#338)"
                    )

    if errors:
        for error in errors:
            print(f"check_installed_package: {error}")
        print("check_installed_package: the installed package differs from the stated surface")
        return 1

    print(
        f"check_installed_package: OK - {headers} public headers across {modules} installed modules, no "
        f"internal or development-only headers, package files and libraries present in {prefix}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
