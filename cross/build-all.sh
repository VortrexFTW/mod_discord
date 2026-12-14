#!/bin/bash
# Cross-builds mod_discord for every supported platform using Docker.
# Usage: cross/build-all.sh [target...]
# Output goes to dist/ (mod_discord_<arch>.so / .dll).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OPENSSL_VER=3.5.10
ZLIB_VER=1.4
LINUX_IMAGE=mod_discord-build-linux
WINDOWS_IMAGE=mstorsjo/llvm-mingw:latest

TARGETS=("$@")
if [ ${#TARGETS[@]} -eq 0 ]; then
	TARGETS=(linux-amd64 linux-arm64 windows-x86 windows-x64)
fi

# Fetch sources once
mkdir -p "$ROOT/cross/.cache"
cd "$ROOT/cross/.cache"
[ -f "openssl-$OPENSSL_VER.tar.gz" ] || curl -fsSLO "https://github.com/openssl/openssl/releases/download/openssl-$OPENSSL_VER/openssl-$OPENSSL_VER.tar.gz"
[ -f "zlib-$ZLIB_VER.tar.gz" ] || curl -fsSLO "https://github.com/madler/zlib/releases/download/v$ZLIB_VER/zlib-$ZLIB_VER.tar.gz"

docker build -q -t "$LINUX_IMAGE" -f "$ROOT/cross/Dockerfile.linux" "$ROOT/cross" >/dev/null

for T in "${TARGETS[@]}"; do
	case "$T" in
		linux-*) IMAGE="$LINUX_IMAGE" ;;
		windows-*) IMAGE="$WINDOWS_IMAGE" ;;
		*) echo "Unknown target: $T" >&2; exit 1 ;;
	esac
	docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e GIT_CONFIG_VALUE_0="*" -v "$ROOT:/src" "$IMAGE" \
		bash /src/cross/build-target.sh "$T"
done

ls -la "$ROOT/dist"
