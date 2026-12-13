#!/usr/bin/env bash
set -euo pipefail

REPO="losfair/minar"
TMP_DIR=""
trap '[ -n "$TMP_DIR" ] && rm -rf "$TMP_DIR"' EXIT

die() { printf 'minar install: %s\n' "$*" >&2; exit 1; }

main() {
    command -v curl >/dev/null 2>&1 || die "curl is required"
    command -v tar >/dev/null 2>&1 || die "tar is required"

    local os arch target ver install_dir asset base_url expected actual
    case "$(uname -s)" in
        Linux)  os="linux" ;;
        Darwin) os="macos" ;;
        *)      die "unsupported OS: $(uname -s)" ;;
    esac
    case "$(uname -m)" in
        x86_64|amd64)  arch="x86_64" ;;
        aarch64|arm64) arch="aarch64" ;;
        *)             die "unsupported architecture: $(uname -m)" ;;
    esac
    target="${os}-${arch}"
    case "$target" in
        linux-x86_64|linux-aarch64|macos-aarch64) ;;
        *) die "no prebuilt binary for ${target}; build from source with: make" ;;
    esac

    if [ -n "${MINAR_VERSION:-}" ]; then
        ver="$MINAR_VERSION"
    else
        local url
        url="$(curl -fsSLI -o /dev/null -w '%{url_effective}' "https://github.com/${REPO}/releases/latest")" \
            || die "failed to resolve latest release"
        ver="${url##*/}"
        [ -n "$ver" ] && [ "$ver" != "latest" ] || die "could not determine latest version from ${url}"
    fi

    if [ -n "${MINAR_INSTALL_DIR:-}" ]; then
        install_dir="$MINAR_INSTALL_DIR"
    elif [ "$(id -u)" -eq 0 ]; then
        install_dir="/usr/local/bin"
    else
        install_dir="${HOME}/.local/bin"
    fi

    asset="minar-${ver}-${target}.tar.gz"
    base_url="https://github.com/${REPO}/releases/download/${ver}"

    TMP_DIR="$(mktemp -d)"

    printf 'Installing minar %s (%s)...\n' "$ver" "$target" >&2
    curl -fsSL -o "${TMP_DIR}/${asset}" "${base_url}/${asset}" || die "failed to download ${asset}"
    curl -fsSL -o "${TMP_DIR}/SHA256SUMS.txt" "${base_url}/SHA256SUMS.txt" || die "failed to download SHA256SUMS.txt"

    expected="$(awk -v f="$asset" '$2 == f { print $1; exit }' "${TMP_DIR}/SHA256SUMS.txt")"
    [ -n "$expected" ] || die "checksum entry for ${asset} not found"
    if command -v sha256sum >/dev/null 2>&1; then
        actual="$(sha256sum "${TMP_DIR}/${asset}" | awk '{ print $1 }')"
    elif command -v shasum >/dev/null 2>&1; then
        actual="$(shasum -a 256 "${TMP_DIR}/${asset}" | awk '{ print $1 }')"
    else
        die "sha256sum or shasum is required to verify download"
    fi
    [ "$actual" = "$expected" ] || die "checksum mismatch for ${asset} (expected ${expected}, got ${actual})"

    tar -xzf "${TMP_DIR}/${asset}" -C "$TMP_DIR"
    local bin="${TMP_DIR}/minar-${ver}-${target}/minar"
    [ -f "$bin" ] || bin="${TMP_DIR}/minar"
    [ -f "$bin" ] || die "archive did not contain minar binary"

    mkdir -p "$install_dir"
    [ ! -d "${install_dir}/minar" ] || die "${install_dir}/minar is a directory"
    cp "$bin" "${install_dir}/.minar.tmp.$$"
    chmod 0755 "${install_dir}/.minar.tmp.$$"
    mv -f "${install_dir}/.minar.tmp.$$" "${install_dir}/minar"

    printf 'Installed minar %s to %s/minar\n' "$ver" "$install_dir" >&2
    case ":${PATH}:" in
        *":${install_dir}:"*) ;;
        *) printf 'Add %s to your PATH:\n  export PATH="%s:$PATH"\n' "$install_dir" "$install_dir" >&2 ;;
    esac
}

main "$@"
