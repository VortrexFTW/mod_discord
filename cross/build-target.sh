#!/bin/bash
# Builds mod_discord for one target inside a build container.
# Usage: build-target.sh <target>   (run by build-all.sh; repo is mounted at /src)
#
# Targets: linux-amd64 linux-arm64 windows-x86 windows-x64
#
# D++, OpenSSL and zlib are linked statically, so each target produces a single
# self-contained module file in dist/.
set -euo pipefail

TARGET="$1"
SRC=/src
OPENSSL_VER=3.5.10
ZLIB_VER=1.4
JOBS=$(nproc)

WORK="$SRC/cross/.build/$TARGET"
DEPS="$WORK/deps"
DIST="$SRC/dist"
CACHE="$SRC/cross/.cache"

OSSL_EXTRA=()
case "$TARGET" in
	linux-amd64)   OS=linux;   CROSS="";                     OSSL_TARGET=linux-x86_64;  PROC=x86_64;  SUFFIX=amd64 ;;
	linux-arm64)   OS=linux;   CROSS=aarch64-linux-gnu-;     OSSL_TARGET=linux-aarch64; PROC=aarch64; SUFFIX=arm64 ;;
	windows-x86)   OS=windows; CROSS=i686-w64-mingw32-;      OSSL_TARGET=mingw;         PROC=x86;     SUFFIX=x86 ;;
	windows-x64)   OS=windows; CROSS=x86_64-w64-mingw32-;    OSSL_TARGET=mingw64;       PROC=AMD64;   SUFFIX=x64 ;;
	*) echo "Unknown target: $TARGET" >&2; exit 1 ;;
esac

if [ "$OS" = linux ]; then
	export CC="${CROSS}gcc" CXX="${CROSS}g++"
	PIC=-fPIC
else
	export CC="${CROSS}clang" CXX="${CROSS}clang++"
	PIC=""
fi
export AR="${CROSS}ar" RANLIB="${CROSS}ranlib"

mkdir -p "$WORK" "$DEPS/lib" "$DEPS/include" "$DIST"

# ---- zlib (static) ----
if [ ! -f "$DEPS/lib/libz.a" ]; then
	echo "==> [$TARGET] zlib $ZLIB_VER"
	rm -rf "$WORK/zlib-$ZLIB_VER"
	tar xzf "$CACHE/zlib-$ZLIB_VER.tar.gz" -C "$WORK"
	(
		cd "$WORK/zlib-$ZLIB_VER"
		for f in adler32 crc32 deflate infback inffast inflate inftrees trees zutil compress uncompr gzclose gzlib gzread gzwrite; do
			$CC -O2 $PIC -c "$f.c" -o "$f.o"
		done
		$AR rcs "$DEPS/lib/libz.a" ./*.o
		cp zlib.h zconf.h "$DEPS/include/"
	)
fi

# ---- OpenSSL (static) ----
if [ ! -f "$DEPS/lib/libssl.a" ]; then
	echo "==> [$TARGET] OpenSSL $OPENSSL_VER"
	rm -rf "$WORK/openssl-$OPENSSL_VER"
	tar xzf "$CACHE/openssl-$OPENSSL_VER.tar.gz" -C "$WORK"
	(
		cd "$WORK/openssl-$OPENSSL_VER"
		./Configure "$OSSL_TARGET" "${OSSL_EXTRA[@]}" \
			no-shared no-module no-tests no-docs no-apps no-legacy \
			--prefix="$DEPS" --libdir=lib $PIC
		make -j"$JOBS" build_libs >/dev/null
		make install_dev >/dev/null
	)
fi

# ---- mod_discord + D++ ----
# Build from a copy of the source tree so per-OS patches in cross/patches/<os>/
# never touch the working tree or the dpp submodule.
echo "==> [$TARGET] mod_discord"
TREE="$WORK/src"
rm -rf "$TREE" "$WORK/build"
mkdir -p "$TREE"
tar -C "$SRC" --exclude=./.git --exclude=./Projects/dpp/.git --exclude=./cross --exclude=./dist \
	--exclude=./build --exclude=./CMake.tmp -cf - . | tar -C "$TREE" -xf -
for P in "$SRC/cross/patches/$OS"/*.patch; do
	[ -f "$P" ] || continue
	echo "    applying $(basename "$P")"
	patch -d "$TREE" -p1 -s < "$P"
done

CMAKE_ARGS=(
	-S "$TREE" -B "$WORK/build" -G Ninja
	-DCMAKE_BUILD_TYPE=Release
	-DCMAKE_C_COMPILER="$CC"
	-DCMAKE_CXX_COMPILER="$CXX"
	-DCMAKE_POSITION_INDEPENDENT_CODE=ON
	-DBUILD_SHARED_LIBS=OFF
	-DBUILD_VOICE_SUPPORT=OFF
	-DDPP_BUILD_TEST=OFF
	-DDPP_INSTALL=OFF
	-DDPP_NO_VCPKG=ON
	-DDPP_NO_CONAN=ON
	-DDPP_NO_CORO=ON
	-DRUN_LDCONFIG=OFF
	-DAVX_TYPE=AVX0
	-DOPENSSL_ROOT_DIR="$DEPS"
	-DOPENSSL_USE_STATIC_LIBS=TRUE
	-DZLIB_INCLUDE_DIR="$DEPS/include"
	-DZLIB_LIBRARY="$DEPS/lib/libz.a"
)
if [ -n "$CROSS" ]; then
	CMAKE_ARGS+=(
		-DCMAKE_SYSTEM_NAME="$([ "$OS" = linux ] && echo Linux || echo Windows)"
		-DCMAKE_SYSTEM_PROCESSOR="$PROC"
		-DCMAKE_FIND_ROOT_PATH="$DEPS"
	)
fi
if [ "$OS" = linux ]; then
	CMAKE_ARGS+=(
		-DCMAKE_SHARED_LINKER_FLAGS="-static-libstdc++ -static-libgcc -Wl,--exclude-libs,ALL -Wl,-z,defs"
	)
else
	# MinGW headers are lowercase but the sources use MSVC spellings; on a
	# case-sensitive filesystem forward the mixed-case names to the real headers.
	SHIM="$WORK/winshim"
	mkdir -p "$SHIM"
	for H in SDKDDKVer.h WinSDKVer.h WinSock2.h Winver.h WS2tcpip.h Windows.h; do
		echo "#include <$(echo "$H" | tr 'A-Z' 'a-z')>" > "$SHIM/$H"
	done
	CMAKE_ARGS+=(
		-DCMAKE_RC_COMPILER="${CROSS}windres"
		-DCMAKE_CXX_FLAGS="-DDPP_STATIC -I$SHIM"
		-DCMAKE_SHARED_LINKER_FLAGS="-static -s"
	)
fi

cmake "${CMAKE_ARGS[@]}"
cmake --build "$WORK/build" --target mod_discord -j"$JOBS"

if [ "$OS" = linux ]; then
	OUT=$(find "$WORK/build/Projects/mod_discord" -maxdepth 1 -name "libmod_discord.so")
	cp "$OUT" "$DIST/mod_discord_$SUFFIX.so"
	echo "==> [$TARGET] dist/mod_discord_$SUFFIX.so"
else
	OUT=$(find "$WORK/build/Projects/mod_discord" -maxdepth 1 -name "*mod_discord*.dll")
	cp "$OUT" "$DIST/mod_discord_$SUFFIX.dll"
	echo "==> [$TARGET] dist/mod_discord_$SUFFIX.dll"
fi
