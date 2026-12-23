#!/bin/bash
#
# LiteBlob WebDAV plugin - Stores LiteBlob objects on a WebDAV server.
# Copyright (C) 2026 Fabrika Charvat s.r.o. All rights reserved.
# Developed by Partoska Laboratory team, <https://lab.partoska.com>
#
# MIT License
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to
# deal in the Software without restriction, including without limitation the
# rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
# sell copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in
# all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
# FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
# IN THE SOFTWARE.
#
# You can contact the author(s) via email at ask <at> partoska.com.
#

# Builds with tests (Debug, sanitizers on) and runs them. Without
# WEBDAV_TEST_URL only the offline tests run. With -l it starts the test
# server of test/server in Docker first and runs everything against it,
# with both upload modes and every shard depth. Set WEBDAV_TEST_CLI to
# the installed liteblob executable to check the installed plugin too.
#
#   ./test.sh                     offline tests
#   ./test.sh -l                  against a local Apache WebDAV (Docker)
#   WEBDAV_TEST_URL=https://dav.example.com/scratch \
#   WEBDAV_USERNAME=... WEBDAV_PASSWORD=... ./test.sh
#
# Further arguments pass to cmake (e.g. -DCMAKE_PREFIX_PATH=<prefix>).

set -e

LOCAL=0
if [ "$1" = "-l" ]; then
    LOCAL=1
    shift
fi

cmake -S . -B ./build -DCMAKE_BUILD_TYPE=Debug -DWITH_SANITIZERS=ON -DWITH_TESTS=ON "$@"
cmake --build ./build --parallel

if [ "${LOCAL}" -eq 0 ]; then
    ./build/liteblob_webdav
    exit $?
fi

PORT=${WEBDAV_TEST_PORT:-18080}
docker build -q -t liteblob-webdav-test test/server >/dev/null
CONTAINER=$(docker run -d --rm -p "127.0.0.1:${PORT}:8080" liteblob-webdav-test)
trap 'docker stop "${CONTAINER}" >/dev/null' EXIT
for _ in $(seq 1 50); do
    curl -s -o /dev/null "http://127.0.0.1:${PORT}/" && break
    sleep 0.2
done

export WEBDAV_TEST_URL="http://127.0.0.1:${PORT}/dav"
export WEBDAV_USERNAME=test WEBDAV_PASSWORD=test WEBDAV_TEST_DEPTHS=012
for MODE in auto spool; do
    echo "== upload=${MODE}"
    WEBDAV_TEST_UPLOAD=${MODE} ./build/liteblob_webdav
done

if [ -n "${WEBDAV_TEST_CLI:-}" ]; then
    (
        unset LITEBLOB_CONFIG LITEBLOB_PLUGIN_PATH LITEBLOB_TOKEN
        LOG=build/webdav-serve.log
        : >"${LOG}"
        "${WEBDAV_TEST_CLI}" serve --plugin webdav -o url="${WEBDAV_TEST_URL}" \
            --address 127.0.0.1 --port 0 --limit 64M --cache 0 \
            --store lbtest-length/store --meta lbtest-length/meta >>"${LOG}" 2>&1 &
        SERVER=$!
        trap 'kill "${SERVER}" 2>/dev/null || true; wait "${SERVER}" || true' EXIT
        for _ in $(seq 1 50); do
            ADDRESS=$(sed -n 's/^.*Listening on: //p' "${LOG}")
            [ -n "${ADDRESS}" ] && break
            kill -0 "${SERVER}" 2>/dev/null || break
            sleep 0.2
        done
        if [ -z "${ADDRESS}" ] || ! grep -Fq 'upload spool' "${LOG}"; then
            cat "${LOG}" >&2
            exit 1
        fi
        export LITEBLOB_URL="http://${ADDRESS}"
        "${WEBDAV_TEST_CLI}" info
        ID=$(printf 'Build passed\n' | "${WEBDAV_TEST_CLI}" put - -t kind=log)
        [ "$("${WEBDAV_TEST_CLI}" get "${ID}")" = "Build passed" ]
        # Cross the memory limit and read the replacement back from WebDAV.
        dd if=/dev/urandom of=build/upload.bin bs=1048576 count=2 2>/dev/null
        "${WEBDAV_TEST_CLI}" put --id "${ID}" build/upload.bin
        "${WEBDAV_TEST_CLI}" get "${ID}" | cmp build/upload.bin -
    )
fi
