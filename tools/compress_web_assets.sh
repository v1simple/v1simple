#!/bin/bash
# Generate gzip copies of JavaScript, CSS and JSON after the frontend build.

set -euo pipefail

echo "Compressing web assets..."

# Run from interface directory
cd "$(dirname "$0")/../interface" || exit 1

BUILD_DIR="build"
if [[ ! -d "$BUILD_DIR" ]]; then
    echo "Build directory not found: $BUILD_DIR" >&2
    exit 1
fi

# Keep HTML readable without gzip. The firmware bundle generator checks each
# gzip copy against its original and selects which versions to embed.
find "$BUILD_DIR" -type f \( -name "*.js" -o -name "*.css" -o -name "*.json" \) -print0 | while IFS= read -r -d '' file; do
    echo "  Compressing: $file"
    gzip -n -9 -k -f "$file"  # -n = deterministic headers; keep originals and refresh stale .gz
done

echo "Web assets compressed."
echo "Runtime originals + .gz files are both in $BUILD_DIR; HTML remains uncompressed"
