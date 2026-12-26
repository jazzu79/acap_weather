#!/usr/bin/env bash
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DO_INSTALL=false
EXPLICIT_VER=""

for arg in "$@"; do
    case "$arg" in
        --install|-i)
            DO_INSTALL=true
            ;;
        --version=*)
            EXPLICIT_VER="${arg#--version=}"
            ;;
        *)
            echo "Usage: $0 [--install|-i] [--version=X.Y.Z]" >&2
            exit 1
            ;;
    esac
done

if [[ -n "$EXPLICIT_VER" ]]; then
    "$DIR/bump_version.sh" "$EXPLICIT_VER"
else
    "$DIR/bump_version.sh"
fi

NEW_VER="$(tr -d '[:space:]' < "$DIR/VERSION")"
EAP_NAME="ACAP_Weather_${NEW_VER//./_}_aarch64.eap"

docker run --rm --network host -v "$DIR:/opt/app" -w /opt/app acap-native-sdk:aarch64 bash -c "
    . /opt/axis/acapsdk/environment-setup* &&
    make clean &&
    acap-build . -a package.conf
"

echo "Built package: $DIR/$EAP_NAME (version $NEW_VER)"

if [[ "$DO_INSTALL" == true ]]; then
    docker run --rm --network host -v "$DIR:/opt/app" acap-native-sdk:aarch64 bash -c "
        . /opt/axis/acapsdk/environment-setup* &&
        mkdir -p /tmp/eap_install &&
        ln -sf /opt/app/${EAP_NAME} /tmp/eap_install/${EAP_NAME} &&
        cp /opt/app/.eap-install.cfg /tmp/eap_install/.eap-install.cfg &&
        cd /tmp/eap_install &&
        (eap-install.sh stop || true) &&
        eap-install.sh install &&
        eap-install.sh start
    "
fi
