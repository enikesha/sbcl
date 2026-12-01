#!/bin/sh
set -e

# Copy what an iOS runtime build needs outside src/runtime: the runtime
# sources with their genesis headers, TLSF, and this build's prefix and ID.
# Run from the SBCL source root after make-host-1.sh.
if [ "$#" -ne 1 ]; then
    echo "Usage: sh tools-for-build/ios-runtime-tree.sh DEST" >&2
    exit 1
fi
mkdir -p "$1/src/runtime" "$1/tlsf-bsd/tlsf" "$1/output"
rsync -a --exclude='*.o' --exclude='*.a' --exclude='*.d' \
    src/runtime/ "$1/src/runtime/"
rsync -a --exclude='*.o' --exclude='*.d' tlsf-bsd/tlsf/ "$1/tlsf-bsd/tlsf/"
cp output/prefix.def output/build-id.inc "$1/output/"
