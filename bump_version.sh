#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
VERSION_FILE="$DIR/VERSION"

if [[ $# -ge 1 && -n "${1:-}" ]]; then
    NEW_VER="$1"
else
    if [[ ! -f "$VERSION_FILE" ]]; then
        echo "1.0.0" > "$VERSION_FILE"
    fi
    CUR_VER="$(tr -d '[:space:]' < "$VERSION_FILE")"
    IFS='.' read -r MAJOR MINOR PATCH <<< "$CUR_VER"
    MAJOR="${MAJOR:-1}"
    MINOR="${MINOR:-0}"
    PATCH="${PATCH:-0}"
    NEW_VER="${MAJOR}.${MINOR}.$((PATCH + 1))"
fi

if [[ ! "$NEW_VER" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "Invalid semantic version: '$NEW_VER' (expected X.Y.Z)" >&2
    exit 1
fi

echo "$NEW_VER" > "$VERSION_FILE"

# Sync manifest.json
sed -i -E "s/\"version\"[[:space:]]*:[[:space:]]*\"[0-9]+\.[0-9]+\.[0-9]+\"/\"version\": \"${NEW_VER}\"/" "$DIR/manifest.json"

# Sync package.conf
cat > "$DIR/package.conf" <<EOF
APPNAME="acap_weather"
APPVERSION="${NEW_VER}"
EOF

# Sync html/index.html title & badge
sed -i -E "s/<title>ACAP_Weather v[0-9]+(\.[0-9]+)+ — Konfiguracja<\/title>/<title>ACAP_Weather v${NEW_VER} — Konfiguracja<\/title>/" "$DIR/html/index.html"
sed -i -E "s/<span class=\"badge\">v[0-9]+(\.[0-9]+)+<\/span>/<span class=\"badge\">v${NEW_VER}<\/span>/" "$DIR/html/index.html"

echo "Version updated to ${NEW_VER}"
