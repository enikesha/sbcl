#!/bin/sh
set -e

# Warm and save with the iOS genesis layout, using a separate macOS runtime.
# The target archives are built in output/ios-runtime/<sdk>.
#
#   sh make-ios-staging.sh prepare STARTUP-DATA.S
#     Build the staging runtime in output/ios-staging, linked with
#     STARTUP-DATA.S, and warm output/sbcl.core with it. Nothing here
#     depends on the image being saved, so one prepared tree serves every
#     save. output/ios-staging-directory names the staging directory
#     relative to this tree.
#
#   sh make-ios-staging.sh save SAVE-SCRIPT.lisp OUT
#     Run SAVE-SCRIPT.lisp on the prepared tree's warm core with the
#     staging runtime, passing OUT, the file it saves the core to. It
#     writes nothing in this tree, so the tree may be read-only.
#
#   sh make-ios-staging.sh SAVE-SCRIPT.lisp STARTUP-DATA.S
#     The earlier form: prepare, then save to the staging directory's
#     saved.core.
usage() {
    echo "Usage: sh make-ios-staging.sh prepare STARTUP-DATA.S" >&2
    echo "       sh make-ios-staging.sh save SAVE-SCRIPT.lisp OUT" >&2
    echo "       sh make-ios-staging.sh SAVE-SCRIPT.lisp STARTUP-DATA.S" >&2
    exit 1
}

prepare() {
    if [ ! -f output/cold-sbcl.core ] ||
       ! grep -qx '#define LISP_FEATURE_IOS_IMAGE' src/runtime/genesis/sbcl.h; then
        echo "Run make.sh with --ios and --ios-image first." >&2
        exit 1
    fi
    diff -qr src/runtime/genesis output/genesis-2
    . output/build-config

    stage=output/ios-staging
    rm -rf "$stage" output/ios-staging-directory
    sh tools-for-build/ios-runtime-tree.sh "$stage"

    xcrun --sdk macosx clang -target arm64-apple-macos14.0 -c "$1" -o "$stage/startup-data.o"
    "$GNUMAKE" $SBCL_MAKE_JOBS -C "$stage/src/runtime" SBCL_IOS_STAGING=yes \
        "LDLIBS=$PWD/$stage/startup-data.o" sbcl

    SBCL_TARGET_RUNTIME="$PWD/$stage/src/runtime/sbcl" \
        SBCL_MAKE_TARGET_2_OPTIONS="${SBCL_MAKE_TARGET_2_OPTIONS:-} --disable-debugger" sh make-target-2.sh
    printf '%s\n' "$stage" > output/ios-staging-directory
}

save() {
    if [ ! -f output/ios-staging-directory ] || [ ! -f output/sbcl.core ]; then
        echo "Run make-ios-staging.sh prepare first." >&2
        exit 1
    fi
    stage=$(cat output/ios-staging-directory)
    "$stage/src/runtime/sbcl" --core output/sbcl.core --noinform --disable-debugger \
        --script "$1" "$2"
}

case "$1" in
    prepare)
        [ "$#" -eq 2 ] && [ -f "$2" ] || usage
        prepare "$2"
        ;;
    save)
        [ "$#" -eq 3 ] && [ -f "$2" ] || usage
        save "$2" "$3"
        ;;
    *)
        [ "$#" -eq 2 ] && [ -f "$1" ] && [ -f "$2" ] || usage
        prepare "$2"
        save "$1" "$(cat output/ios-staging-directory)/saved.core"
        ;;
esac
