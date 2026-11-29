#!/usr/bin/env bash
# cibuildwheel before-all (Linux): runs once per manylinux container.
#
# Clones vcpkg at the commit vcpkg.json names as its builtin-baseline, so the
# container resolves exactly the port versions the SDK's own CI uses, and
# bootstraps it. VCPKG_FORCE_SYSTEM_BINARIES (pyproject environment) makes
# vcpkg use the cmake and ninja installed here; aarch64 Linux requires that,
# and x86_64 gets the same tools for parity.
set -euo pipefail

if command -v dnf >/dev/null 2>&1; then
    dnf install -y zip unzip tar git curl
else
    yum install -y zip unzip tar git curl
fi

# CMake < 4: some ports at this baseline still declare cmake_minimum_required
# below 3.5, which CMake 4 refuses (CMAKE_POLICY_VERSION_MINIMUM is the
# fallback for any CMake 4 still invoked).
python=/opt/python/cp312-cp312/bin/python
"$python" -m pip install --quiet "cmake>=3.24,<4" ninja
ln -sf "$(dirname "$python")/cmake" /usr/local/bin/cmake
ln -sf "$(dirname "$python")/ninja" /usr/local/bin/ninja

repository=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
baseline=$("$python" -c "import json,sys; print(json.load(open(sys.argv[1]))['builtin-baseline'])" \
    "$repository/vcpkg.json")
if [ ! -x /opt/vcpkg/vcpkg ]; then
    rm -rf /opt/vcpkg
    git clone --quiet https://github.com/microsoft/vcpkg.git /opt/vcpkg
    git -C /opt/vcpkg checkout --quiet "$baseline"
    /opt/vcpkg/bootstrap-vcpkg.sh -disableMetrics
fi

# The binary cache directory (VCPKG_BINARY_SOURCES "files,<dir>,readwrite")
# must exist before vcpkg writes to it.
if [[ "${VCPKG_BINARY_SOURCES:-}" =~ files,([^,\;]+) ]]; then
    mkdir -p "${BASH_REMATCH[1]}"
fi
