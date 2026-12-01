#!/usr/bin/env bash
#***************************************************************************
#                                  _   _ ____  _
#  Project                     ___| | | |  _ \| |
#                             / __| | | | |_) | |
#                            | (__| |_| |  _ <| |___
#                             \___|\___/|_| \_\_____|
#
# Copyright (C) Daniel Stenberg, <daniel@haxx.se>, et al.
#
# This software is licensed as described in the file COPYING, which
# you should have received as part of this distribution. The terms
# are also available at https://curl.se/docs/copyright.html.
#
# You may opt to use, copy, modify, merge, publish, distribute and/or sell
# copies of the Software, and permit persons to whom the Software is
# furnished to do so, under the terms of the COPYING file.
#
# This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
# KIND, either express or implied.
#
# SPDX-License-Identifier: curl
#
###########################################################################
#
# run.sh [runs] [seconds] [multi-threads] [easy-threads]
#
# Builds libcurl of this source tree with ThreadSanitizer and debug
# assertions, links the stress test against it, runs it against server.py and
# summarizes the ThreadSanitizer reports. See README.md.
#
# Environment:
#   BUILD    build and output directory
#            (default: ${TMPDIR:-/tmp}/curl-share-pool-stress)
#   CC       compiler (default: cc)
#   OPT      optimization level (default: -O0, see README.md)
#   SSL_DIR  root of an OpenSSL installation: build with TLS and use HTTPS
#
# Exit code of a run: 0 = no report, 1 = no transfer succeeded,
# 66 = ThreadSanitizer reports, 134 = debug assertion, 139 = crash.

set -eu

RUNS=${1:-3}
SECS=${2:-20}
NMULTI=${3:-6}
NEASY=${4:-2}
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
BUILD=${BUILD:-${TMPDIR:-/tmp}/curl-share-pool-stress}
CC=${CC:-cc}
SAN="-fsanitize=thread -g ${OPT:--O0} -fno-omit-frame-pointer"

SSL_ARGS="-DCURL_ENABLE_SSL=OFF"
SSL_LIBS=
if [ -n "${SSL_DIR:-}" ]; then
  SSL_ARGS="-DCURL_ENABLE_SSL=ON -DCURL_USE_OPENSSL=ON -DOPENSSL_ROOT_DIR=$SSL_DIR"
  SSL_LIBS="-L$SSL_DIR/lib -Wl,-rpath,$SSL_DIR/lib -lssl -lcrypto -ldl"
fi

mkdir -p "$BUILD"
# shellcheck disable=SC2086
cmake -S "$SRC" -B "$BUILD/curl" -G "Unix Makefiles" \
  -DCMAKE_C_COMPILER="$CC" -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="$SAN" \
  -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DBUILD_CURL_EXE=OFF \
  -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF \
  -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF \
  -DENABLE_DEBUG=ON -DENABLE_CURLDEBUG=OFF \
  -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF \
  -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF \
  -DCURL_DISABLE_LDAP=ON -DCURL_DISABLE_LDAPS=ON \
  $SSL_ARGS > "$BUILD/cmake.log" 2>&1 ||
  { tail -30 "$BUILD/cmake.log"; exit 1; }
cmake --build "$BUILD/curl" -j 8 > "$BUILD/make.log" 2>&1 ||
  { grep -n "error" "$BUILD/make.log" | head -20; exit 1; }
LIB=$(find "$BUILD/curl/lib" -name "libcurl*.a" | head -1)
# shellcheck disable=SC2086
"$CC" $SAN -I"$SRC/include" -DCURL_STATICLIB "$HERE/stress.c" "$LIB" \
  $SSL_LIBS -lz -lpthread -o "$BUILD/stress"

OUT=$BUILD/out
rm -rf "$OUT"
mkdir -p "$OUT"

if [ -n "${SSL_DIR:-}" ]; then
  if [ ! -f "$BUILD/cert.pem" ]; then
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$BUILD/key.pem" \
      -out "$BUILD/crt.pem" -days 30 -subj /CN=localhost \
      > "$BUILD/openssl.log" 2>&1 ||
      { cat "$BUILD/openssl.log"; exit 1; }
    cat "$BUILD/crt.pem" "$BUILD/key.pem" > "$BUILD/cert.pem"
  fi
  export STRESS_CERT="$BUILD/cert.pem"
fi

# pick three free ports, retry on failure to bind
SERVER=
for _ in 1 2 3 4 5 6 7 8; do
  PORT=$((20000 + RANDOM % 20000))
  python3 "$HERE/server.py" "$PORT" $((PORT + 1)) $((PORT + 2)) \
    > "$OUT/server.log" 2>&1 &
  SERVER=$!
  sleep 1
  grep -q listening "$OUT/server.log" && break
  kill "$SERVER" 2> /dev/null || true
  SERVER=
done
if [ -z "$SERVER" ]; then
  echo "server did not start:"
  cat "$OUT/server.log"
  exit 1
fi
trap 'kill "$SERVER" 2> /dev/null' EXIT

RESULT=0
for i in $(seq 1 "$RUNS"); do
  RC=0
  TSAN_OPTIONS="halt_on_error=0 history_size=7 log_path=$OUT/tsan.$i" \
    timeout -s KILL $((SECS * 6 + 120)) \
    "$BUILD/stress" "$SECS" "$PORT" $((PORT + 1)) $((PORT + 2)) \
    "$NMULTI" "$NEASY" > "$OUT/run.$i.log" 2> "$OUT/run.$i.err" || RC=$?
  echo "run $i: exit $RC $(grep -h '^total' "$OUT/run.$i.log" || true)"
  [ "$RC" = 0 ] || RESULT=1
done

echo "--- results of the last run"
grep -h "^results" "$OUT/run.$RUNS.log" | tr ';' '\n' | sed 's/^ */    /' |
  grep -v '^ *$' || true
echo "--- ThreadSanitizer reports ($RUNS runs of $SECS s)"
echo "total: $(cat "$OUT"/tsan.* 2> /dev/null |
  grep -c '^WARNING: ThreadSanitizer' || true)"
cat "$OUT"/tsan.* 2> /dev/null | grep -h "^SUMMARY: ThreadSanitizer" |
  sed "s# (/[^)]*)##; s#$SRC/##; s#SUMMARY: ThreadSanitizer: ##" |
  sort | uniq -c | sort -rn || true
cat "$OUT"/tsan.* "$OUT"/run.*.err 2> /dev/null |
  grep -h "ThreadSanitizer: SEGV\|Assertion\|no transfer succeeded" |
  sed "s#$SRC/##; s#^==[0-9]*==##; s# on unknown address.*##" |
  sort | uniq -c || true
exit $RESULT
