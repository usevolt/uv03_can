#!/usr/bin/env bash
#
# Builds the third-party libraries needed by the Windows (mingw-w64) UI build
# of uvcan: GLFW (windowing/GL context/input) and FreeType (font rendering),
# as static libs, plus stages GLEW's amalgamated source (compiled straight into
# uvcan), and the MQTT client of the Fleet tab: libmosquitto and the OpenSSL it
# does its TLS with, static too. The headers + .a files are staged into include/ and lib/, which the
# makefile's win target points at (-Ithirdparty_win/include -Lthirdparty_win/lib).
#
# Requires: x86_64-w64-mingw32-gcc, cmake, curl, perl. Run from this directory:
#   ./build.sh
#
set -euo pipefail
cd "$(dirname "$0")"

GLFW_VER=3.4
GLEW_VER=2.2.0
FT_VER=2.13.3
OPENSSL_VER=3.5.4
MOSQ_VER=2.0.22

mkdir -p src include lib
cd src

# --- download official sources (idempotent) ---
[ -f glfw.zip ]        || curl -fsSL -o glfw.zip        "https://github.com/glfw/glfw/releases/download/${GLFW_VER}/glfw-${GLFW_VER}.zip"
[ -f glew.tgz ]        || curl -fsSL -o glew.tgz        "https://github.com/nigels-com/glew/releases/download/glew-${GLEW_VER}/glew-${GLEW_VER}.tgz"
[ -f freetype.tar.gz ] || curl -fsSL -o freetype.tar.gz "https://download.savannah.gnu.org/releases/freetype/freetype-${FT_VER}.tar.gz"

[ -f openssl.tar.gz ]  || curl -fsSL -o openssl.tar.gz  "https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VER}/openssl-${OPENSSL_VER}.tar.gz"
[ -f mosquitto.tar.gz ] || curl -fsSL -o mosquitto.tar.gz "https://mosquitto.org/files/source/mosquitto-${MOSQ_VER}.tar.gz"

unzip -q -o glfw.zip
tar xzf glew.tgz
tar xzf freetype.tar.gz
tar xzf openssl.tar.gz
tar xzf mosquitto.tar.gz
# libmosquitto cannot open a TLS connection on Windows as released: see the patch
patch -s -p1 -d mosquitto-${MOSQ_VER} < ../mosquitto-win-tls-connect.patch

TOOLCHAIN="$(pwd)/../mingw-toolchain.cmake"

# --- GLFW (static) ---
cmake -S glfw-${GLFW_VER} -B glfw-${GLFW_VER}/build -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" \
	-DGLFW_BUILD_EXAMPLES=OFF -DGLFW_BUILD_TESTS=OFF -DGLFW_BUILD_DOCS=OFF \
	-DGLFW_BUILD_WAYLAND=OFF -DGLFW_BUILD_X11=OFF -DBUILD_SHARED_LIBS=OFF
cmake --build glfw-${GLFW_VER}/build -j"$(nproc)"

# --- FreeType (static, minimal: no zlib/png/harfbuzz/brotli/bzip2) ---
cmake -S freetype-${FT_VER} -B freetype-${FT_VER}/build -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN}" \
	-DBUILD_SHARED_LIBS=OFF -DFT_DISABLE_ZLIB=ON -DFT_DISABLE_BZIP2=ON \
	-DFT_DISABLE_PNG=ON -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BROTLI=ON
cmake --build freetype-${FT_VER}/build -j"$(nproc)"

# --- OpenSSL (static, a TLS client and little else). The config directory is
# one that only an administrator can write to, as OpenSSL loads openssl.cnf from
# it. ---
(
	cd openssl-${OPENSSL_VER}
	./Configure mingw64 --cross-compile-prefix=x86_64-w64-mingw32- \
		--prefix="C:/Program Files/OpenSSL" \
		--openssldir="C:/Program Files/Common Files/SSL" \
		no-shared no-apps no-tests no-docs no-module no-dso no-engine no-legacy \
		no-autoload-config no-quic no-dtls no-comp no-cms no-ts no-srp no-psk \
		no-ct no-cmp no-ssl3 no-tls1 no-tls1_1 no-weak-ssl-ciphers \
		no-idea no-seed no-camellia no-aria no-bf no-cast no-rc2 no-rc4 no-des \
		no-sm2 no-sm3 no-sm4 no-whirlpool no-mdc2 no-md4 no-rmd160 no-gost \
		no-ml-dsa no-slh-dsa
	make -j"$(nproc)" build_generated
	make -j"$(nproc)" libssl.a libcrypto.a
)

# --- libmosquitto (static, single threaded: src/mqtt.c pumps it itself) ---
(
	cd mosquitto-${MOSQ_VER}/lib
	rm -f ./*.o libmosquitto.a
	for f in *.c; do
		x86_64-w64-mingw32-gcc -c -O2 -ffunction-sections -fdata-sections \
			-D_WIN32_WINNT=0x0601 -DWIN32 -DWITH_TLS -DLIBMOSQUITTO_STATIC \
			-DVERSION=\"${MOSQ_VER}\" -I. -I.. -I../include -I../deps \
			-I../../openssl-${OPENSSL_VER}/include -o "${f%.c}.o" "$f"
	done
	x86_64-w64-mingw32-ar rcs libmosquitto.a ./*.o
)

# --- stage headers, libs and GLEW source ---
cd ..
rm -rf include/GLFW include/GL include/freetype include/ft2build.h
cp -r src/glfw-${GLFW_VER}/include/GLFW       include/
cp -r src/glew-${GLEW_VER}/include/GL         include/
cp    src/freetype-${FT_VER}/include/ft2build.h include/
cp -r src/freetype-${FT_VER}/include/freetype include/
cp    src/glfw-${GLFW_VER}/build/src/libglfw3.a    lib/
cp    src/freetype-${FT_VER}/build/libfreetype.a   lib/
cp    src/glew-${GLEW_VER}/src/glew.c              glew.c
cp    src/mosquitto-${MOSQ_VER}/include/mosquitto.h include/
cp    src/mosquitto-${MOSQ_VER}/lib/libmosquitto.a  lib/
cp    src/openssl-${OPENSSL_VER}/libssl.a           lib/
cp    src/openssl-${OPENSSL_VER}/libcrypto.a        lib/
x86_64-w64-mingw32-strip --strip-debug lib/libmosquitto.a lib/libssl.a lib/libcrypto.a

echo "Done. Staged: $(ls lib/) and include/{GLFW,GL,freetype,ft2build.h,mosquitto.h} + glew.c"
