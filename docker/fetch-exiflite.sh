#!/bin/sh
# Downloads the exiflite release zip for one platform and unpacks it
# so that the destination directory has the include/ + lib/ layout
# cmake/ExifliteTarget.cmake expects for EXIFLITE_ROOT.
#
# Runs on the HOST (the Makefile calls it before the Linux/Windows container
# builds, macbuild/build.sh calls it natively on macOS). It is NOT an image
# build step: the builder image knows nothing about exiflite, which keeps
# the image cache key stable across exiflite bumps -- see exiflite.env.
#
# Usage: fetch-exiflite.sh <linux|macos|windows> <dest-dir>
#
#   Pins come from docker/exiflite.env (EXIFLITE_REPO, EXIFLITE_RELEASE,
#   EXIFLITE_SHA256_<PLATFORM>).
#
#   Idempotent: when <dest-dir> already holds an unpacked zip of the pinned
#   release, nothing is downloaded, so rebuilds stay offline. Set
#   EXIFLITE_REFRESH=1 to fetch again anyway -- that is how a rolling
#   pre-release (latest-dev) is advanced locally; CI starts from a clean
#   checkout and therefore always picks up the newest asset.
#
#   GH_TOKEN or GITHUB_TOKEN, if set, authenticates the GitHub API call that
#   resolves the release's asset name. Unauthenticated calls are limited to
#   60 per hour per IP, which shared CI runners can exhaust.
#
# The zips hold one top-level folder named like the zip (without .zip); its
# contents are moved to <dest-dir>, i.e. <dest-dir>/include/exiflite.h,
# <dest-dir>/lib/libexiflite.a, plus LICENSE and LICENSE-THIRD-PARTY (the
# zlib notice), which the deploy scripts ship. A .release stamp records what is there.
#
# A sibling of fetch-lexiftool.sh (same pin scheme, same release layout);
# kept separate so each dependency's pins and checks stay readable.
set -eu

PLATFORM=${1:?"usage: fetch-exiflite.sh <linux|macos|windows> <dest-dir>"}
DEST=${2:?"usage: fetch-exiflite.sh <linux|macos|windows> <dest-dir>"}
PROJECT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

. "$PROJECT/docker/exiflite.env"

case "$PLATFORM" in
    linux)   PINNED_SHA256=${EXIFLITE_SHA256_LINUX:-} ;;
    macos)   PINNED_SHA256=${EXIFLITE_SHA256_MACOS:-} ;;
    windows) PINNED_SHA256=${EXIFLITE_SHA256_WINDOWS:-} ;;
    *) echo "fetch-exiflite.sh: unknown platform '$PLATFORM' (linux|macos|windows)" >&2; exit 1 ;;
esac

STAMP="$DEST/.release"

# ---------------------------------------------------------------------------
# Already there? The stamp's first line is the release the directory was
# unpacked from; a changed pin in exiflite.env therefore triggers a refetch.
# ---------------------------------------------------------------------------
if [ -z "${EXIFLITE_REFRESH:-}" ] \
   && [ -f "$DEST/include/exiflite.h" ] && [ -f "$DEST/lib/libexiflite.a" ] \
   && [ -f "$STAMP" ] && [ "$(sed -n 1p "$STAMP")" = "$EXIFLITE_RELEASE" ]; then
    echo "exiflite already at $DEST ($(sed -n 2p "$STAMP")); EXIFLITE_REFRESH=1 to refetch"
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
# Resolve the asset. exiflite names every release asset after its
# git-describe identity -- a rolling pre-release (exiflite-linux-v0.0.0-2-
# ga41f659.zip) and a version tag alike (v0.0.1 carries
# exiflite-linux-v0.0.1-0-g789d703.zip, not exiflite-linux-v0.0.1.zip as
# lexiftool's tags would) -- so the release API is asked which
# exiflite-<platform>-*.zip the release holds. The API also reports the
# asset's sha256 digest, used below when no hash is pinned; a version tag
# must have its hash pinned (exiflite.env).
# ---------------------------------------------------------------------------
API_DIGEST=
case "$EXIFLITE_RELEASE" in
    v[0-9]*)
        [ -n "$PINNED_SHA256" ] || {
            echo "fetch-exiflite.sh: EXIFLITE_RELEASE=$EXIFLITE_RELEASE is a version tag but no EXIFLITE_SHA256_* is pinned for $PLATFORM (docker/exiflite.env)" >&2
            exit 1
        }
        ;;
esac
echo "--- resolving exiflite-$PLATFORM asset of $EXIFLITE_REPO release '$EXIFLITE_RELEASE':"
JSON=$(curl_gh -H "Accept: application/vnd.github+json" \
        "https://api.github.com/repos/$EXIFLITE_REPO/releases/tags/$EXIFLITE_RELEASE")
# One asset object per line, then the line that names our zip. The
# nested uploader object has no "name"/"digest"/"browser_download_url"
# keys, so a plain sed over the asset's line finds the right ones.
ASSET_LINE=$(printf '%s' "$JSON" | tr -d '\n' | awk '{ gsub(/},[ \t]*{/, "}\n{"); print }' \
             | grep "\"name\": *\"exiflite-$PLATFORM-[^\"]*\.zip\"" | head -n 1 || true)
[ -n "$ASSET_LINE" ] || {
    echo "fetch-exiflite.sh: release '$EXIFLITE_RELEASE' of $EXIFLITE_REPO has no exiflite-$PLATFORM-*.zip asset" >&2
    exit 1
}
ASSET=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"name": *"\(exiflite-[^"]*\.zip\)".*/\1/p')
URL=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"browser_download_url": *"\([^"]*\)".*/\1/p')
API_DIGEST=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"digest": *"sha256:\([0-9a-f]*\)".*/\1/p')
[ -n "$ASSET" ] && [ -n "$URL" ] || {
    echo "fetch-exiflite.sh: could not parse the asset entry:" >&2
    printf '%s\n' "$ASSET_LINE" >&2
    exit 1
}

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
        echo "fetch-exiflite.sh: sha256 mismatch for $ASSET" >&2
        echo "  pinned (exiflite.env): $PINNED_SHA256" >&2
        echo "  actual:                 $ACTUAL" >&2
        exit 1
    }
    echo "sha256 OK (pinned): $ACTUAL"
elif [ -n "$API_DIGEST" ]; then
    [ "$ACTUAL" = "$API_DIGEST" ] || {
        echo "fetch-exiflite.sh: sha256 mismatch for $ASSET" >&2
        echo "  release API digest: $API_DIGEST" >&2
        echo "  actual:             $ACTUAL" >&2
        exit 1
    }
    echo "sha256 OK (release API digest): $ACTUAL"
else
    echo "WARNING: no hash to verify $ASSET against (no EXIFLITE_SHA256_* pinned, no API digest); sha256 $ACTUAL"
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
    echo "fetch-exiflite.sh: expected exactly one top-level folder in $ASSET, got:" >&2
    ls "$TMP/x" >&2
    exit 1
}
[ -f "$TMP/x/$FOLDER/include/exiflite.h" ] && [ -f "$TMP/x/$FOLDER/lib/libexiflite.a" ] \
   && [ -s "$TMP/x/$FOLDER/LICENSE" ] && [ -s "$TMP/x/$FOLDER/LICENSE-THIRD-PARTY" ] || {
    echo "fetch-exiflite.sh: $ASSET does not contain include/exiflite.h, lib/libexiflite.a, LICENSE and LICENSE-THIRD-PARTY" >&2
    exit 1
}

rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"
mv "$TMP/x/$FOLDER" "$DEST"
printf '%s\n%s\n%s\n' "$EXIFLITE_RELEASE" "$ASSET" "$ACTUAL" > "$STAMP"

echo "exiflite at $DEST ($ASSET):"
ls "$DEST" "$DEST/lib"
