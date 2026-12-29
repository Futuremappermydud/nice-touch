#!/usr/bin/env bash

cleanup_install() {
    if [[ -n $model_stage ]]; then rm -rf -- "$model_stage"; fi
    if [[ $models_only == true ]]; then return; fi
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

prepare_model() {
    local root=$1
    if [[ ! -f $root/quest/quest_models.py || ! -x $root/build/evpr-run ]]; then
        echo 'This version lacks EVPR tools. Install an EVPR-capable Nice Touch release first.' >&2
        exit 1
    fi
    mkdir -p "$models"
    model_stage=$(mktemp -d "$models/.install.XXXXXXXX")
    echo 'Extracting the EVPR model from your Quest 3 update…'
    python3 -I "$root/quest/quest_models.py" --out "$model_stage" "${archive[@]}" -- "$firmware"
    echo 'Checking the model with a CPU inference…'
    "$root/build/evpr-run" "$model_stage/$model_name/model.ptl" --threads 4 >/dev/null
}

install_model() {
    local dest="$models/$model_name"
    mkdir -p "$dest"
    # Stage on the state filesystem so replacing the model is an atomic rename.
    mv -fT -- "$model_stage/$model_name/source.json" "$dest/source.json"
    mv -fT -- "$model_stage/$model_name/model.ptl" "$dest/model.ptl"
    echo "Installed $dest/model.ptl"
    echo 'The camera service setting is unchanged. Calibrate and test before enabling EVPR.'
    echo "https://github.com/Futuremappermydud/nice-touch/blob/$(<"$target/VERSION")/docs/evpr.md#calibrate-and-test"
}

main() (
    set -euo pipefail

    # The app passes the release tag it offered; with none, install the latest release.
    tag='' firmware='' model_stage=''
    models_only=false
    archive=()
    while (( $# )); do
        case "$1" in
            --firmware|--firmware-zip)
                if [[ -n $firmware || -z ${2-} || $2 == --* ]]; then
                    echo 'Specify one --firmware HTTPS_BASE_URL or --firmware-zip FILE_OR_HTTPS_URL.' >&2
                    exit 2
                fi
                firmware=$2
                if [[ $1 == --firmware ]]; then archive=(--archive); fi
                shift ;;
            --models-only) models_only=true ;;
            -h|--help)
                echo 'Usage: install.sh [TAG | --models-only] [--firmware HTTPS_BASE_URL | --firmware-zip FILE_OR_HTTPS_URL]'
                echo 'Without firmware, install or update Nice Touch and keep any existing EVPR model.'
                echo 'Use --models-only with an existing EVPR-capable install to skip the app download.'
                exit 0 ;;
            -*) echo 'Unknown option. Use --help for usage.' >&2; exit 2 ;;
            *) if [[ -n $tag ]]; then echo 'Expected only one release tag.' >&2; exit 2; fi
               tag=$1 ;;
        esac
        shift
    done
    if $models_only && [[ -z $firmware || -n $tag ]]; then
        echo '--models-only needs firmware and cannot be combined with a release tag.' >&2
        exit 2
    fi
    if [[ -n $firmware ]]; then
        command -v python3 >/dev/null || { echo 'EVPR model extraction needs Python 3.' >&2; exit 1; }
        if [[ $firmware != https://* ]]; then
            if [[ ${#archive[@]} -gt 0 || $firmware == *://* ]]; then
                echo 'Use HTTPS for firmware downloads, or --firmware-zip with a local file.' >&2
                exit 2
            fi
            [[ -f $firmware ]] || { echo 'Quest 3 firmware file not found.' >&2; exit 1; }
        fi
    fi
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

    models="$HOME/.local/state/nice-touch/quest-models"
    model_name=extended_volume_pose_regression
    if $models_only; then
        trap cleanup_install EXIT
        prepare_model "$target"
        install_model
        exit 0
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
    if [[ -n $firmware ]]; then prepare_model "$payload"; fi
    touch "$payload/$marker"

    if [[ -d "$target" ]]; then
        mv -T -- "$target" "$previous"
    fi
    mv -T -- "$payload" "$target"
    bash "$target/steamvr/install.sh" --prebuilt
    committed=true
    if [[ -n $firmware ]]; then install_model; fi
)

main "$@"
