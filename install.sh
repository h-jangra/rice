#!/bin/sh
set -eu

REPO="h-jangra/rice"
PREFIX="${PREFIX:-$HOME/.local}"
VERSION="${VERSION:-latest}"

case "${1:-}" in
    -h|--help)
        printf 'Usage: [PREFIX=~/.local] [VERSION=latest] sh install.sh\n'
        exit 0
        ;;
esac

[ "$(uname -s)" = "Linux" ] || { printf 'error: Linux only\n' >&2; exit 1; }

case "$(uname -m)" in
    x86_64|amd64)  ARCH="x86_64" ;;
    aarch64|arm64) ARCH="aarch64" ;;
    *) printf 'error: unsupported architecture: %s\n' "$(uname -m)" >&2; exit 1 ;;
esac

ARCHIVE="rice-${ARCH}-linux.tar.gz"
if [ "$VERSION" = "latest" ]; then
    URL="https://github.com/${REPO}/releases/latest/download/${ARCHIVE}"
    SUMS_URL="https://github.com/${REPO}/releases/latest/download/SHA256SUMS"
else
    URL="https://github.com/${REPO}/releases/download/${VERSION}/${ARCHIVE}"
    SUMS_URL="https://github.com/${REPO}/releases/download/${VERSION}/SHA256SUMS"
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

printf 'Downloading %s...\n' "$URL"
curl --proto '=https' --tlsv1.2 -fsSL "$URL" -o "${TMPDIR}/${ARCHIVE}"
if curl --proto '=https' --tlsv1.2 -fsSL "$SUMS_URL" -o "${TMPDIR}/SHA256SUMS" 2>/dev/null; then
    (cd "$TMPDIR" && grep " ${ARCHIVE}$" SHA256SUMS | sha256sum -c -) || { printf 'error: checksum verification failed\n' >&2; exit 1; }
else
    printf 'warning: SHA256SUMS not found; skipping checksum verification\n' >&2
fi
tar -C "$TMPDIR" -xzf "${TMPDIR}/${ARCHIVE}" --strip-components=1 --no-same-owner --no-same-permissions

[ -f "${TMPDIR}/rice" ] || { printf 'error: invalid release archive\n' >&2; exit 1; }

install -Dm755 "${TMPDIR}/rice"                 "${PREFIX}/bin/rice"
install -Dm644 "${TMPDIR}/man/rice.1"            "${PREFIX}/share/man/man1/rice.1"
install -Dm644 "${TMPDIR}/completions/rice.bash" "${PREFIX}/share/bash-completion/completions/rice"
install -Dm644 "${TMPDIR}/completions/_rice"     "${PREFIX}/share/zsh/site-functions/_rice"
install -Dm644 "${TMPDIR}/completions/rice.fish" "${PREFIX}/share/fish/vendor_completions.d/rice.fish"

"${PREFIX}/bin/rice" --version
printf 'Installed rice to %s\n' "$PREFIX"
