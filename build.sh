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

usage() {
    echo "Usage: $0 [-d] [-s] [-t] [-j <jobs>] [-- <cmake options>]"
    echo "Options:"
    echo "  -d    Make debug build"
    echo "  -s    Include sanitizers"
    echo "  -t    Include tests"
    echo "  -j    Enable parallel build"
    echo "Find LiteBlob installed elsewhere with -- -DCMAKE_PREFIX_PATH=<prefix>."
}

BUILD="Release"
SAN="OFF"
TEST="OFF"
JOBS="--parallel 1"

while getopts ":hdstj:" OPT; do
    case ${OPT} in
        h)
            usage
            exit 0
            ;;
        d)
            BUILD="Debug"
            ;;
        s)
            SAN="ON"
            ;;
        t)
            TEST="ON"
            ;;
        j)
            JOBS="--parallel ${OPTARG}"
            ;;
        \?)
            echo "Invalid option: -${OPTARG}" >&2
            usage
            exit 1
            ;;
    esac
done
shift $((OPTIND - 1))

cmake -S . -B ./build -DCMAKE_BUILD_TYPE=${BUILD} -DWITH_SANITIZERS=${SAN} -DWITH_TESTS=${TEST} "$@" || exit 1
cmake --build ./build ${JOBS} || exit 1

exit 0
