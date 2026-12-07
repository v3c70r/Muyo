#!/usr/bin/env python3
"""Compatibility entry point: the RenderGraph-only name of `scripts/api_docs.py`.

The documentation pipeline covers every documented module now (docs/README.md). This name keeps
working for the commands written against it - the CI workflows, `scripts/sanity.sh`, the CMake
target - and for the `PUBLIC_HEADERS` import in scripts/check_installed_package.py. Nothing here
is specific to the RenderGraph any more: `--check`, `--self-test` and the default generate mode
behave exactly as `scripts/api_docs.py` does. New callers should name that script.
"""

from __future__ import annotations

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from api_docs import (  # noqa: E402  (the import path is set up just above)
    DOCS_DIR,
    GENERATED_MD,
    HEADER_DIR,
    INTERNAL_HEADERS,
    MODULES,
    OVERVIEW,
    PUBLIC_DOCS,
    PUBLIC_HEADERS,
    PUBLIC_SURFACE_BEGIN,
    PUBLIC_SURFACE_END,
    REPO_ROOT,
    doxygen_version,
    find_doxygen,
    main,
    self_test,
    verify_header_classification,
    verify_install_lists,
    verify_public_header_self_containment,
)

__all__ = [
    "DOCS_DIR", "GENERATED_MD", "HEADER_DIR", "INTERNAL_HEADERS", "MODULES", "OVERVIEW", "PUBLIC_DOCS",
    "PUBLIC_HEADERS", "PUBLIC_SURFACE_BEGIN", "PUBLIC_SURFACE_END", "REPO_ROOT", "doxygen_version",
    "find_doxygen", "main", "self_test", "verify_header_classification", "verify_install_lists",
    "verify_public_header_self_containment",
]

if __name__ == "__main__":
    raise SystemExit(main())
