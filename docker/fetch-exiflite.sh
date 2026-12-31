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
#   The release comes from docker/exiflite.env (EXIFLITE_REPO,
#   EXIFLITE_RELEASE, default `latest` = the newest regular GitHub release);
#   both can be overridden from the environment.
#
#   Freshness: a version tag (vX.Y.Z) already unpacked in <dest-dir> is
#   reused without any network access. For `latest` (or a rolling
#   pre-release such as latest-dev) the GitHub release API is asked which
#   asset that currently is -- one small request -- and the zip is downloaded
#   only when it differs from what <dest-dir> holds. When the API cannot be
#   reached, the existing copy is kept with a message, so offline rebuilds
#   still work. EXIFLITE_REFRESH=1 downloads again unconditionally.
#
#   GH_TOKEN or GITHUB_TOKEN, if set, authenticates the GitHub API call.
#   Unauthenticated calls are limited to 60 per hour per IP, which shared CI
#   runners can exhaust.
#
# The zips hold one top-level folder named like the zip (without .zip); its
# contents are moved to <dest-dir>, i.e. <dest-dir>/include/exiflite.h,
# <dest-dir>/lib/libexiflite.a, plus LICENSE and LICENSE-THIRD-PARTY (the
# zlib notice), which the deploy scripts ship. A .release stamp records what
# is there: the requested release, the asset name (the deploy scripts take the
# version shown in licenses/README.txt from it), its sha256 and the resolved
# tag.
#
# A sibling of fetch-lexiftool.sh (same release scheme, same layout); kept
# separate so each dependency's checks stay readable.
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
# Resolve the release through the GitHub API: `latest` is GitHub's "Latest"
# release (newest non-prerelease, non-draft), anything else a tag. The asset
# is found by pattern in the release's asset list rather than by constructing
# its name: exiflite names every asset after its git-describe identity, a
# version tag included (v0.0.1 holds exiflite-linux-v0.0.1-0-g789d703.zip,
# not exiflite-linux-v0.0.1.zip as lexiftool's tags would). The
# API also reports the asset's sha256 digest, which the download is checked
# against. Sets TAG, ASSET, URL, API_DIGEST; returns 1 when the API cannot be
# queried (offline, rate limit, unknown tag).
# ---------------------------------------------------------------------------
resolve() {
    case "$EXIFLITE_RELEASE" in
        latest) API="https://api.github.com/repos/$EXIFLITE_REPO/releases/latest" ;;
        *)      API="https://api.github.com/repos/$EXIFLITE_REPO/releases/tags/$EXIFLITE_RELEASE" ;;
    esac
    JSON=$(curl_gh --connect-timeout 10 --max-time 60 \
                   -H "Accept: application/vnd.github+json" "$API") || return 1
    TAG=$(printf '%s\n' "$JSON" | sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p' | head -n 1)
    # One asset object per line, then the line that names our zip. The
    # nested uploader object has no "name"/"digest"/"browser_download_url"
    # keys, so a plain sed over the asset's line finds the right ones.
    ASSET_LINE=$(printf '%s' "$JSON" | tr -d '\n' | awk '{ gsub(/},[ \t]*{/, "}\n{"); print }' \
                 | grep "\"name\": *\"exiflite-$PLATFORM-[^\"]*\.zip\"" | head -n 1 || true)
    [ -n "$ASSET_LINE" ] || {
        echo "fetch-exiflite.sh: release '$EXIFLITE_RELEASE' ($TAG) of $EXIFLITE_REPO has no exiflite-$PLATFORM-*.zip asset" >&2
        exit 1
    }
    ASSET=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"name": *"\(exiflite-[^"]*\.zip\)".*/\1/p')
    URL=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"browser_download_url": *"\([^"]*\)".*/\1/p')
    API_DIGEST=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"digest": *"sha256:\([0-9a-f]*\)".*/\1/p')
    [ -n "$ASSET" ] && [ -n "$URL" ] && [ -n "$TAG" ] || {
        echo "fetch-exiflite.sh: could not parse the release/asset entry:" >&2
        printf '%s\n' "$ASSET_LINE" >&2
        exit 1
    }
    echo "--- exiflite release '$EXIFLITE_RELEASE' of $EXIFLITE_REPO is $TAG: $ASSET"
}

# ---------------------------------------------------------------------------
# Already there? The stamp records the requested release (line 1), the asset
# (2) and its sha256 (3). A version tag requested again is reused offline;
# otherwise the API decides, and an unchanged asset is kept (only the stamp
# is rewritten when merely the requested name changed, e.g. v0.0.1 -> latest).
# ---------------------------------------------------------------------------
RESOLVED=
if [ -z "${EXIFLITE_REFRESH:-}" ] \
   && [ -f "$DEST/include/exiflite.h" ] && [ -f "$DEST/lib/libexiflite.a" ] && [ -f "$STAMP" ]; then
    HAVE_RELEASE=$(sed -n 1p "$STAMP")
    HAVE_ASSET=$(sed -n 2p "$STAMP")
    HAVE_SHA256=$(sed -n 3p "$STAMP")
    if [ "$HAVE_RELEASE" = "$EXIFLITE_RELEASE" ]; then
        case "$EXIFLITE_RELEASE" in
            v[0-9]*)
                echo "exiflite already at $DEST ($HAVE_ASSET); EXIFLITE_REFRESH=1 to refetch"
                exit 0
                ;;
        esac
        if ! resolve; then
            echo "exiflite: cannot query the GitHub release API -- keeping $HAVE_ASSET at $DEST (offline?)"
            exit 0
        fi
    else
        resolve || {
            echo "fetch-exiflite.sh: cannot query release '$EXIFLITE_RELEASE' of $EXIFLITE_REPO through the GitHub API" >&2
            exit 1
        }
    fi
    RESOLVED=1
    if [ "$ASSET" = "$HAVE_ASSET" ] && { [ -z "$API_DIGEST" ] || [ "$API_DIGEST" = "$HAVE_SHA256" ]; }; then
        printf '%s\n%s\n%s\n%s\n' "$EXIFLITE_RELEASE" "$HAVE_ASSET" "$HAVE_SHA256" "$TAG" > "$STAMP"
        echo "exiflite at $DEST is up to date ($HAVE_ASSET); EXIFLITE_REFRESH=1 to refetch"
        exit 0
    fi
    echo "exiflite at $DEST holds $HAVE_ASSET -- updating"
fi

if [ -z "$RESOLVED" ]; then
    resolve || {
        echo "fetch-exiflite.sh: cannot query release '$EXIFLITE_RELEASE' of $EXIFLITE_REPO through the GitHub API" >&2
        exit 1
    }
fi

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
        echo "  pinned (EXIFLITE_SHA256_*): $PINNED_SHA256" >&2
        echo "  actual:                      $ACTUAL" >&2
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
printf '%s\n%s\n%s\n%s\n' "$EXIFLITE_RELEASE" "$ASSET" "$ACTUAL" "$TAG" > "$STAMP"

echo "exiflite $TAG at $DEST ($ASSET):"
ls "$DEST" "$DEST/lib"
