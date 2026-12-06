#!/bin/sh
set -eu

REPO="h-jangra/rice"
PREFIX="${PREFIX:-$HOME/.local}"
VERSION="${VERSION:-latest}"

case "$1" in
    --help|-h)
        printf 'Usage: install.sh [--prefix PATH] [--version TAG]\n'
        printf 'Env: PREFIX (default ~/.local), VERSION (default latest)\n'
        exit 0
        ;;
esac

OS="$(uname -s)"
[ "$OS" = "Linux" ] || {
    printf 'error: unsupported OS: %s (Linux only)\n' "$OS" >&2
    exit 1
}

case "$(uname -m)" in
    x86_64|amd64)  ARCH="x86_64" ;;
    aarch64|arm64) ARCH="aarch64" ;;
    *)
        printf 'error: unsupported architecture: %s\n' "$(uname -m)" >&2
        exit 1
        ;;
esac

ARCHIVE="rice-${ARCH}-linux.tar.gz"
if [ "$VERSION" = "latest" ]; then
    URL="https://github.com/${REPO}/releases/latest/download/${ARCHIVE}"
else
    URL="https://github.com/${REPO}/releases/download/${VERSION}/${ARCHIVE}"
fi

TMPDIR="$(mktemp -d)"
trap 'rm -rf "$TMPDIR"' EXIT

printf 'Downloading %s...\n' "$URL"
curl --proto '=https' --tlsv1.2 -fsSL "$URL" -o "${TMPDIR}/${ARCHIVE}"

# Verify checksum if published
if curl --proto '=https' --tlsv1.2 -fsSL "${URL}.sha256" -o "${TMPDIR}/${ARCHIVE}.sha256" 2>/dev/null; then
    if command -v sha256sum >/dev/null 2>&1; then
        ( cd "$TMPDIR" && sha256sum -c "${ARCHIVE}.sha256" ) || {
            printf 'error: checksum mismatch\n' >&2; exit 1;
        }
    fi
fi

# Validate archive contents before extracting
tar -tzf "${TMPDIR}/${ARCHIVE}" > "${TMPDIR}/files"
TOP="$(sed -n '1s,/.*,,p' "${TMPDIR}/files")"
[ -n "$TOP" ] || { printf 'error: invalid archive\n' >&2; exit 1; }
case "$TOP" in
    rice-*-linux) ;;
    *) printf 'error: unexpected archive root: %s\n' "$TOP" >&2; exit 1 ;;
esac
while IFS= read -r f; do
    case "$f" in
        "$TOP"/*) ;;
        *) printf 'error: unexpected entry: %s\n' "$f" >&2; exit 1 ;;
    esac
    case "/$f/" in
        *"/../"*|*"/./"*) printf 'error: unsafe entry: %s\n' "$f" >&2; exit 1 ;;
    esac
done < "${TMPDIR}/files"

tar -C "$TMPDIR" -xzf "${TMPDIR}/${ARCHIVE}" \
    --no-same-owner --no-same-permissions

PKG_DIR="$TMPDIR/$TOP"
[ -f "${PKG_DIR}/rice" ] || {
    printf 'error: invalid release archive\n' >&2
    exit 1
}

install -d \
    "${PREFIX}/bin" \
    "${PREFIX}/share/man/man1" \
    "${PREFIX}/share/bash-completion/completions" \
    "${PREFIX}/share/zsh/site-functions" \
    "${PREFIX}/share/fish/vendor_completions.d"

install -m 755 "${PKG_DIR}/rice" "${PREFIX}/bin/rice"
install -m 644 "${PKG_DIR}/man/rice.1" "${PREFIX}/share/man/man1/rice.1"
install -m 644 "${PKG_DIR}/completions/rice.bash" "${PREFIX}/share/bash-completion/completions/rice"
install -m 644 "${PKG_DIR}/completions/_rice" "${PREFIX}/share/zsh/site-functions/_rice"
install -m 644 "${PKG_DIR}/completions/rice.fish" "${PREFIX}/share/fish/vendor_completions.d/rice.fish"

"${PREFIX}/bin/rice" --version
printf 'Installed rice to %s\n' "$PREFIX"
