#!/bin/sh
set -eu

version=$1
cc=$2

compiler=$("$cc" -dM -E -x c /dev/null | awk '
    $2 == "__clang_major__"      { clang_major = $3 }
    $2 == "__clang_minor__"      { clang_minor = $3 }
    $2 == "__clang_patchlevel__" { clang_patch = $3 }
    $2 == "__GNUC__"             { gcc_major = $3 }
    $2 == "__GNUC_MINOR__"       { gcc_minor = $3 }
    $2 == "__GNUC_PATCHLEVEL__"  { gcc_patch = $3 }
    END {
        if (clang_major)
            printf "Clang %d.%d.%d", clang_major, clang_minor, clang_patch
        else if (gcc_major)
            printf "GCC %d.%d.%d", gcc_major, gcc_minor, gcc_patch
        else
            exit 1
    }
')

cat <<HEADER
#ifndef _NUVIX_GENERATED_VERSION_H
#define _NUVIX_GENERATED_VERSION_H

#define NUVIX_VERSION "$version"
#define NUVIX_COMPILER "$compiler"

#endif
HEADER
