#!/bin/sh
# Reconstruct the pinned Linux x86_64 SDK from local devkitPro package archives.
set -eu
if [ "$#" -ne 2 ]; then
    echo "Usage: $0 PACKAGE_DIRECTORY NEW_SDK_DIRECTORY" >&2
    exit 2
fi
script_dir=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
packages=$(CDPATH='' cd -- "$1" && pwd)
mkdir -- "$2"
destination=$(CDPATH='' cd -- "$2" && pwd)
cd "$packages"
sha256sum -c "$script_dir/sdk.sha256"
while read -r hash archive; do
    tar --zstd -xf "$archive" -C "$destination" opt/devkitpro
done < "$script_dir/sdk.sha256"
printf 'SDK root is %s/opt/devkitpro\n' "$destination"
