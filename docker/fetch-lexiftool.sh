#!/bin/sh
# Downloads the lexiftool C API release zip for one platform and unpacks it
# so that the destination directory has the include/ + lib/ layout
# cmake/LexiftoolTarget.cmake expects for LEXIFTOOL_ROOT.
#
# Runs on the HOST (the Makefile calls it before the Linux/Windows container
# builds, macbuild/build.sh calls it natively on macOS). It is NOT an image
# build step: the builder image knows nothing about lexiftool, which keeps
# the image cache key stable across lexiftool bumps -- see lexiftool.env.
#
# Usage: fetch-lexiftool.sh <linux|macos|windows> <dest-dir>
#
#   Pins come from docker/lexiftool.env (LEXIFTOOL_REPO, LEXIFTOOL_RELEASE,
#   LEXIFTOOL_SHA256_<PLATFORM>).
#
#   Idempotent: when <dest-dir> already holds an unpacked zip of the pinned
#   release, nothing is downloaded, so rebuilds stay offline. Set
#   LEXIFTOOL_REFRESH=1 to fetch again anyway -- that is how a rolling
#   pre-release (latest-dev) is advanced locally; CI starts from a clean
#   checkout and therefore always picks up the newest asset.
#
#   GH_TOKEN or GITHUB_TOKEN, if set, authenticates the GitHub API call that
#   resolves a pre-release's asset name. Unauthenticated calls are limited to
#   60 per hour per IP, which shared CI runners can exhaust.
#
# The zips hold one top-level folder named like the zip (without .zip); its
# contents are moved to <dest-dir>, i.e. <dest-dir>/include/lexiftool.h,
# <dest-dir>/lib/liblexiftool.a, plus LICENSE, LICENSE-THIRD-PARTY and
# licenses/, which the deploy scripts ship. A .release stamp records what is
# there.
set -eu

PLATFORM=${1:?"usage: fetch-lexiftool.sh <linux|macos|windows> <dest-dir>"}
DEST=${2:?"usage: fetch-lexiftool.sh <linux|macos|windows> <dest-dir>"}
PROJECT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

. "$PROJECT/docker/lexiftool.env"

case "$PLATFORM" in
    linux)   PINNED_SHA256=${LEXIFTOOL_SHA256_LINUX:-} ;;
    macos)   PINNED_SHA256=${LEXIFTOOL_SHA256_MACOS:-} ;;
    windows) PINNED_SHA256=${LEXIFTOOL_SHA256_WINDOWS:-} ;;
    *) echo "fetch-lexiftool.sh: unknown platform '$PLATFORM' (linux|macos|windows)" >&2; exit 1 ;;
esac

STAMP="$DEST/.release"

# ---------------------------------------------------------------------------
# Already there? The stamp's first line is the release the directory was
# unpacked from; a changed pin in lexiftool.env therefore triggers a refetch.
# ---------------------------------------------------------------------------
if [ -z "${LEXIFTOOL_REFRESH:-}" ] \
   && [ -f "$DEST/include/lexiftool.h" ] && [ -f "$DEST/lib/liblexiftool.a" ] \
   && [ -f "$STAMP" ] && [ "$(sed -n 1p "$STAMP")" = "$LEXIFTOOL_RELEASE" ]; then
    echo "lexiftool C API already at $DEST ($(sed -n 2p "$STAMP")); LEXIFTOOL_REFRESH=1 to refetch"
    exit 0
fi

# ---------------------------------------------------------------------------
# Tools. sha256sum is coreutils (Linux); macOS has shasum instead. unzip is
# on every CI runner and dev machine seen so far; python's zipfile module
# is the fallback (it does not restore the .so/.dylib symlinks in the zip,
# which does not matter for the static archive we use).
# ---------------------------------------------------------------------------
sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    else
        shasum -a 256 "$1" | cut -d' ' -f1
    fi
}

TOKEN=${GH_TOKEN:-${GITHUB_TOKEN:-}}
curl_gh() {
    if [ -n "$TOKEN" ]; then
        curl -fsSL -H "Authorization: Bearer $TOKEN" "$@"
    else
        curl -fsSL "$@"
    fi
}

# ---------------------------------------------------------------------------
# Resolve the asset. A version tag names its asset deterministically
# (lexiftool's package.sh: the bare tag on an exact release); anything else
# is a rolling pre-release whose asset name carries a git-describe identity,
# so the release API is asked which lexiftool-capi-<platform>-*.zip it holds.
# The API also reports the asset's sha256 digest, used below when no hash is
# pinned.
# ---------------------------------------------------------------------------
API_DIGEST=
case "$LEXIFTOOL_RELEASE" in
    v[0-9]*)
        ASSET="lexiftool-capi-$PLATFORM-$LEXIFTOOL_RELEASE.zip"
        URL="https://github.com/$LEXIFTOOL_REPO/releases/download/$LEXIFTOOL_RELEASE/$ASSET"
        ;;
    *)
        echo "--- resolving lexiftool-capi-$PLATFORM asset of $LEXIFTOOL_REPO release '$LEXIFTOOL_RELEASE':"
        JSON=$(curl_gh -H "Accept: application/vnd.github+json" \
                "https://api.github.com/repos/$LEXIFTOOL_REPO/releases/tags/$LEXIFTOOL_RELEASE")
        # One asset object per line, then the line that names our zip. The
        # nested uploader object has no "name"/"digest"/"browser_download_url"
        # keys, so a plain sed over the asset's line finds the right ones.
        ASSET_LINE=$(printf '%s' "$JSON" | tr -d '\n' | awk '{ gsub(/},[ \t]*{/, "}\n{"); print }' \
                     | grep "\"name\": *\"lexiftool-capi-$PLATFORM-[^\"]*\.zip\"" | head -n 1 || true)
        [ -n "$ASSET_LINE" ] || {
            echo "fetch-lexiftool.sh: release '$LEXIFTOOL_RELEASE' of $LEXIFTOOL_REPO has no lexiftool-capi-$PLATFORM-*.zip asset" >&2
            exit 1
        }
        ASSET=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"name": *"\(lexiftool-capi-[^"]*\.zip\)".*/\1/p')
        URL=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"browser_download_url": *"\([^"]*\)".*/\1/p')
        API_DIGEST=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"digest": *"sha256:\([0-9a-f]*\)".*/\1/p')
        [ -n "$ASSET" ] && [ -n "$URL" ] || {
            echo "fetch-lexiftool.sh: could not parse the asset entry:" >&2
            printf '%s\n' "$ASSET_LINE" >&2
            exit 1
        }
        ;;
esac

# ---------------------------------------------------------------------------
# Download + verify.
# ---------------------------------------------------------------------------
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

echo "--- downloading $URL"
curl -fsSL -o "$TMP/$ASSET" "$URL"

ACTUAL=$(sha256_of "$TMP/$ASSET")
if [ -n "$PINNED_SHA256" ]; then
    [ "$ACTUAL" = "$PINNED_SHA256" ] || {
        echo "fetch-lexiftool.sh: sha256 mismatch for $ASSET" >&2
        echo "  pinned (lexiftool.env): $PINNED_SHA256" >&2
        echo "  actual:                 $ACTUAL" >&2
        exit 1
    }
    echo "sha256 OK (pinned): $ACTUAL"
elif [ -n "$API_DIGEST" ]; then
    [ "$ACTUAL" = "$API_DIGEST" ] || {
        echo "fetch-lexiftool.sh: sha256 mismatch for $ASSET" >&2
        echo "  release API digest: $API_DIGEST" >&2
        echo "  actual:             $ACTUAL" >&2
        exit 1
    }
    echo "sha256 OK (release API digest): $ACTUAL"
else
    echo "WARNING: no hash to verify $ASSET against (no LEXIFTOOL_SHA256_* pinned, no API digest); sha256 $ACTUAL"
fi

# ---------------------------------------------------------------------------
# Unpack and flatten the single top-level folder into DEST.
# ---------------------------------------------------------------------------
if command -v unzip >/dev/null 2>&1; then
    unzip -q "$TMP/$ASSET" -d "$TMP/x"
else
    python3 -m zipfile -e "$TMP/$ASSET" "$TMP/x"
fi

FOLDER=$(ls "$TMP/x")
[ "$(printf '%s\n' "$FOLDER" | wc -l)" -eq 1 ] && [ -d "$TMP/x/$FOLDER" ] || {
    echo "fetch-lexiftool.sh: expected exactly one top-level folder in $ASSET, got:" >&2
    ls "$TMP/x" >&2
    exit 1
}
[ -f "$TMP/x/$FOLDER/include/lexiftool.h" ] && [ -f "$TMP/x/$FOLDER/lib/liblexiftool.a" ] || {
    echo "fetch-lexiftool.sh: $ASSET does not contain include/lexiftool.h and lib/liblexiftool.a" >&2
    exit 1
}

rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"
mv "$TMP/x/$FOLDER" "$DEST"
printf '%s\n%s\n%s\n' "$LEXIFTOOL_RELEASE" "$ASSET" "$ACTUAL" > "$STAMP"

echo "lexiftool C API at $DEST ($ASSET):"
ls "$DEST" "$DEST/lib"
