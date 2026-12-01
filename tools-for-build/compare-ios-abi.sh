#!/bin/sh
set -e

# Compare the constants groveled from the iPhoneOS and iOS Simulator SDK
# headers. One Lisp build serves both SDKs, so any byte difference fails,
# and each differing constant is printed with both SDKs' values.
if [ "$#" -ne 2 ] || [ ! -f "$1" ] || [ ! -f "$2" ]; then
    echo "Usage: sh tools-for-build/compare-ios-abi.sh IPHONEOS IPHONESIMULATOR" >&2
    exit 2
fi
if cmp -s "$1" "$2"; then
    exit 0
fi

echo "The iphoneos and iphonesimulator SDKs disagree on groveled header constants:" >&2
awk '
# Join each top-level form onto one line without comments, and key it by
# its package and the name it defines.
function record(file, form,    t, key, value, n) {
    n = split(form, t, " ")
    if (t[1] == "(in-package") {
        package[file] = t[2]
        gsub(/[")]/, "", package[file])
        return
    }
    if (t[1] == "(defconstant" || (t[1] == "(define-alien-type" && t[2] != "nil")) {
        key = t[2]
        value = substr(form, length(t[1]) + length(t[2]) + 3)
    } else if (t[1] == "(define-alien-type" && t[3] == "(struct") {
        key = "struct " t[4]
        value = substr(form, length(t[1]) + length(t[2]) + length(t[3]) + length(t[4]) + 5)
        sub(/\)$/, "", value)
    } else {
        key = form
        value = "present"
    }
    sub(/\)$/, "", value)
    key = package[file] "::" key
    if (!((key) in seen)) {
        seen[key] = 1
        order[++count] = key
    }
    values[file, key] = value
}
FNR == 1 { file++; form = ""; depth = 0; package[file] = "" }
{
    line = $0
    sub(/;.*/, "", line)
    if (form == "" && line !~ /^\(/) next
    form = form " " line
    depth += gsub(/\(/, "(", line) - gsub(/\)/, ")", line)
    if (depth > 0) next
    gsub(/[ \t]+/, " ", form)
    sub(/^ /, "", form)
    sub(/ $/, "", form)
    record(file, form)
    form = ""
}
END {
    for (i = 1; i <= count; i++) {
        key = order[i]
        a = ((1, key) in values) ? values[1, key] : "(absent)"
        b = ((2, key) in values) ? values[2, key] : "(absent)"
        if (a != b) {
            printf "  %s: iphoneos=%s iphonesimulator=%s\n", key, a, b
            differences++
        }
    }
    if (!differences)
        print "  (no constant differs; the files differ in comments or layout)"
}' "$1" "$2" >&2
diff -u "$1" "$2" >&2 || true
exit 1
