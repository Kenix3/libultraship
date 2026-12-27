#!/bin/sh
set -eu
export LC_ALL=C

nm_tool=$1
readelf_tool=$2
object=$3
rename_map=$4

"$nm_tool" --defined-only -g "$object" > "$object.symbols"
"$readelf_tool" --section-groups "$object" > "$object.groups"
{
    awk 'NF == 3 { print $3 }' "$object.symbols"
    awk '/^COMDAT group section / {
        signature = $(NF - 3)
        print substr(signature, 2, length(signature) - 2)
    }' "$object.groups"
} | sort -u | awk '!/^_ZN3uam/ { print $1, "uamp_" $1 }' > "$rename_map"
