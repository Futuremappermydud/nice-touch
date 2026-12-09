#!/usr/bin/env bash

cleanup_install() {
    if [[ $committed == false ]]; then
        if [[ ! -d "$payload" && -f "$target/$marker" ]]; then
            mv -T -- "$target" "$staging/failed" || return
        fi
        if [[ -d "$previous" ]] && ! mv -T -- "$previous" "$target"; then
            echo "Previous installation saved at $previous" >&2
            return
        fi
    fi
    rm -rf -- "$staging"
}

main() (
    set -euo pipefail

    # The app passes the release tag it offered; with none, install the latest release.
    tag=${1-}
    if [[ -n $tag && ! $tag =~ ^[A-Za-z0-9_][A-Za-z0-9._-]{0,63}$ ]]; then
        echo "Not a release tag: $tag" >&2
        exit 2
    fi
    if [[ $(uname -sm) != 'Linux aarch64' ]] || (( EUID == 0 )); then
        echo 'Run this installer as your regular user on the Steam Frame.' >&2
        exit 1
    fi

    data_dir="$HOME/.local/share"
    target="$data_dir/nice-touch"
    marker=.nice-touch-release
    mkdir -p "$data_dir"
    exec 9>>"$data_dir/.nice-touch-install.lock"
    if ! flock -n 9; then
        echo 'Another Nice Touch installation is in progress.' >&2
        exit 1
    fi
    if [[ -L "$target" || -e "$target/.git" || ( -e "$target" && ! -f "$target/$marker" ) ]]; then
        echo "An existing installation or checkout is at $target. Move it aside before installing a release." >&2
        exit 1
    fi

    staging=$(mktemp -d "$data_dir/.nice-touch-install.XXXXXXXX")
    payload="$staging/payload"
    previous="$staging/previous"
    committed=false
    mkdir "$payload"
    trap cleanup_install EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM

    releases=https://github.com/Futuremappermydud/nice-touch/releases
    if [[ -n $tag ]]; then
        url="$releases/download/$tag/nice-touch-linux-arm64.tar.gz"
        echo "Downloading Nice Touch $tag…"
    else
        url="$releases/latest/download/nice-touch-linux-arm64.tar.gz"
        echo 'Downloading the latest Nice Touch release…'
    fi
    curl --fail --silent --show-error --location --retry 3 "$url" -o "$staging/release.tar.gz"
    tar -xzf "$staging/release.tar.gz" -C "$payload"
    [[ -f "$payload/steamvr/install.sh" ]] || { echo 'The release archive is missing its SteamVR installer.' >&2; exit 1; }
    if [[ -n $tag ]] && ! { [[ -f "$payload/VERSION" ]] && [[ $(<"$payload/VERSION") == "$tag" ]]; }; then
        echo "The downloaded release is not Nice Touch $tag." >&2
        exit 1
    fi
    touch "$payload/$marker"

    if [[ -d "$target" ]]; then
        mv -T -- "$target" "$previous"
    fi
    mv -T -- "$payload" "$target"
    bash "$target/steamvr/install.sh" --prebuilt
    committed=true
)

main "$@"
