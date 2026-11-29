#!/bin/sh
set -e

# Warm and save with the iOS genesis layout, using a separate macOS runtime.
# The target archive and its object files remain in src/runtime.
if [ "$#" -ne 2 ] || [ ! -f "$1" ] || [ ! -f "$2" ]; then
    echo "Usage: sh make-ios-staging.sh SAVE-SCRIPT.lisp STARTUP-DATA.S" >&2
    exit 1
fi
if [ ! -f output/cold-sbcl.core ] ||
   ! grep -qx '#define LISP_FEATURE_IOS_IMAGE' src/runtime/genesis/sbcl.h; then
    echo "Run make.sh with --ios-sdk and --ios-image first." >&2
    exit 1
fi
diff -qr src/runtime/genesis output/genesis-2
. output/build-config

stage=$(mktemp -d "$PWD/output/ios-staging.XXXXXX")
mkdir -p "$stage/src/runtime" "$stage/tlsf-bsd/tlsf" "$stage/output"
rsync -a --exclude='*.o' --exclude='*.a' --exclude='*.d' \
    src/runtime/ "$stage/src/runtime/"
rsync -a --exclude='*.o' --exclude='*.d' tlsf-bsd/tlsf/ "$stage/tlsf-bsd/tlsf/"
cp output/prefix.def output/build-id.inc "$stage/output/"

xcrun --sdk macosx clang -target arm64-apple-macos14.0 -c "$2" -o "$stage/startup-data.o"
"$GNUMAKE" $SBCL_MAKE_JOBS -C "$stage/src/runtime" SBCL_IOS_STAGING=yes \
    "LDLIBS=$stage/startup-data.o" sbcl

runtime="$stage/src/runtime/sbcl"
SBCL_TARGET_RUNTIME="$runtime" \
    SBCL_MAKE_TARGET_2_OPTIONS="${SBCL_MAKE_TARGET_2_OPTIONS:-} --disable-debugger" sh make-target-2.sh
"$runtime" --core output/sbcl.core --noinform --disable-debugger \
    --script "$1" "$stage/saved.core"
printf '%s\n' "$stage" > output/ios-staging-directory
