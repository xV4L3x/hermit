#!/usr/bin/env bash
# Builds the release archives of hermit for the current machine.
#
#   packaging/build-release.sh <version> <platform>
#
# <platform> only names the archives (macos-arm64, linux-x86_64, ...). With
# WITH_MCP=1 the archive also bundles the MCP server (`hermit mcp`) and is named
# hermit-mcp-...; otherwise `mcp` is left out to keep the REPL archive small.
# Output, in dist/:
#   hermit[-mcp]-<version>-<platform>.tar.gz          the app (frozen with PyInstaller)
#   hermit[-mcp]-<version>-<platform>.tar.gz.sha256   its checksum
#
# Needs CMake, a C++20 compiler, and a Python with requirements.txt and
# PyInstaller installed. $PYTHON selects the interpreter (default: python3).
set -euo pipefail

VERSION="${1:?usage: $0 <version> <platform>}"
PLATFORM="${2:?usage: $0 <version> <platform>}"
PYTHON="$(command -v "${PYTHON:-python3}")"

cd "$(dirname "$0")/.."
ROOT="$PWD"
DIST="$ROOT/dist"
if [[ "${WITH_MCP:-}" == "1" ]]; then APP="hermit-mcp-$VERSION-$PLATFORM"; else APP="hermit-$VERSION-$PLATFORM"; fi

CMAKE_ARGS=(-DCMAKE_BUILD_TYPE=Release -DPython3_EXECUTABLE="$PYTHON")
if [[ "$(uname -s)" == "Darwin" ]]; then
    CMAKE_ARGS+=(-DCMAKE_OSX_DEPLOYMENT_TARGET=11.0)
fi

sha256() {
    if command -v sha256sum >/dev/null; then sha256sum "$@"; else shasum -a 256 "$@"; fi
}

rm -rf "$DIST/$APP" "$DIST/$APP.tar.gz" "$DIST/$APP.tar.gz.sha256"
mkdir -p "$DIST"

echo "==> Python module"
cmake -S . -B "$DIST/_cmake-app" "${CMAKE_ARGS[@]}" -DHERMIT_BUILD_TESTS=OFF
cmake --build "$DIST/_cmake-app" --target _libhbc --parallel

echo "==> REPL executable${WITH_MCP:+ (with MCP server)}"
# cli/editor/__init__ loads its submodules lazily (so the MCP server can import
# the encoders without pulling in prompt_toolkit); PyInstaller cannot follow that,
# hence --collect-submodules cli.editor. mcp is bundled only for the hermit-mcp
# archive, and explicitly excluded otherwise so the REPL archive stays small.
PYI_EXTRA=()
if [[ "${WITH_MCP:-}" == "1" ]]; then
    # Scope the collection to the server packages: --collect-all mcp pulls in
    # mcp.cli, which needs the optional `typer`, and aborts the build.
    PYI_EXTRA+=(--collect-submodules hermit_mcp
                --collect-submodules mcp.server --collect-submodules mcp.shared
                --hidden-import mcp.types --exclude-module mcp.cli --exclude-module typer
                --collect-submodules uvicorn --collect-submodules sse_starlette
                --collect-submodules starlette --collect-submodules pydantic)
else
    PYI_EXTRA+=(--exclude-module mcp)
fi
"$PYTHON" -m PyInstaller --noconfirm --clean --onedir --name hermit \
    --distpath "$DIST/_pyi" --workpath "$DIST/_pyi-work" --specpath "$DIST/_pyi-work" \
    --paths "$ROOT" --paths "$DIST/_cmake-app/bindings" --hidden-import _libhbc \
    --collect-submodules cli.editor \
    --collect-submodules pygments --collect-submodules rich --collect-submodules prompt_toolkit \
    "${PYI_EXTRA[@]}" \
    packaging/entry.py

mkdir "$DIST/$APP"
cp -R "$DIST/_pyi/hermit/hermit" "$DIST/_pyi/hermit/_internal" README.md LICENSE "$DIST/$APP/"

echo "==> Archive"
cd "$DIST"
tar -czf "$APP.tar.gz" "$APP"
sha256 "$APP.tar.gz" > "$APP.tar.gz.sha256"
cat "$APP.tar.gz.sha256"
