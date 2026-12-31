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
#   The release comes from docker/lexiftool.env (LEXIFTOOL_REPO,
#   LEXIFTOOL_RELEASE, default `latest` = the newest regular GitHub release);
#   both can be overridden from the environment.
#
#   Freshness: a version tag (vX.Y.Z) already unpacked in <dest-dir> is
#   reused without any network access. For `latest` (or a rolling
#   pre-release such as latest-dev) the GitHub release API is asked which
#   asset that currently is -- one small request -- and the zip is downloaded
#   only when it differs from what <dest-dir> holds. When the API cannot be
#   reached, the existing copy is kept with a message, so offline rebuilds
#   still work. LEXIFTOOL_REFRESH=1 downloads again unconditionally.
#
#   GH_TOKEN or GITHUB_TOKEN, if set, authenticates the GitHub API call.
#   Unauthenticated calls are limited to 60 per hour per IP, which shared CI
#   runners can exhaust.
#
# The zips hold one top-level folder named like the zip (without .zip); its
# contents are moved to <dest-dir>, i.e. <dest-dir>/include/lexiftool.h,
# <dest-dir>/lib/liblexiftool.a, plus LICENSE, LICENSE-THIRD-PARTY and
# licenses/, which the deploy scripts ship. A .release stamp records what is
# there: the requested release, the asset name (the deploy scripts take the
# version shown in licenses/README.txt from it), its sha256 and the resolved
# tag.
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
# its name (version tags carry bare names, lexiftool-capi-linux-v13.69.1.zip;
# pre-releases a git-describe identity, ...-v13.64.0-1-g9007092.zip). The
# API also reports the asset's sha256 digest, which the download is checked
# against. Sets TAG, ASSET, URL, API_DIGEST; returns 1 when the API cannot be
# queried (offline, rate limit, unknown tag).
# ---------------------------------------------------------------------------
resolve() {
    case "$LEXIFTOOL_RELEASE" in
        latest) API="https://api.github.com/repos/$LEXIFTOOL_REPO/releases/latest" ;;
        *)      API="https://api.github.com/repos/$LEXIFTOOL_REPO/releases/tags/$LEXIFTOOL_RELEASE" ;;
    esac
    JSON=$(curl_gh --connect-timeout 10 --max-time 60 \
                   -H "Accept: application/vnd.github+json" "$API") || return 1
    TAG=$(printf '%s\n' "$JSON" | sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p' | head -n 1)
    # One asset object per line, then the line that names our zip. The
    # nested uploader object has no "name"/"digest"/"browser_download_url"
    # keys, so a plain sed over the asset's line finds the right ones.
    ASSET_LINE=$(printf '%s' "$JSON" | tr -d '\n' | awk '{ gsub(/},[ \t]*{/, "}\n{"); print }' \
                 | grep "\"name\": *\"lexiftool-capi-$PLATFORM-[^\"]*\.zip\"" | head -n 1 || true)
    [ -n "$ASSET_LINE" ] || {
        echo "fetch-lexiftool.sh: release '$LEXIFTOOL_RELEASE' ($TAG) of $LEXIFTOOL_REPO has no lexiftool-capi-$PLATFORM-*.zip asset" >&2
        exit 1
    }
    ASSET=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"name": *"\(lexiftool-capi-[^"]*\.zip\)".*/\1/p')
    URL=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"browser_download_url": *"\([^"]*\)".*/\1/p')
    API_DIGEST=$(printf '%s' "$ASSET_LINE" | sed -n 's/.*"digest": *"sha256:\([0-9a-f]*\)".*/\1/p')
    [ -n "$ASSET" ] && [ -n "$URL" ] && [ -n "$TAG" ] || {
        echo "fetch-lexiftool.sh: could not parse the release/asset entry:" >&2
        printf '%s\n' "$ASSET_LINE" >&2
        exit 1
    }
    echo "--- lexiftool release '$LEXIFTOOL_RELEASE' of $LEXIFTOOL_REPO is $TAG: $ASSET"
}

# ---------------------------------------------------------------------------
# Already there? The stamp records the requested release (line 1), the asset
# (2) and its sha256 (3). A version tag requested again is reused offline;
# otherwise the API decides, and an unchanged asset is kept (only the stamp
# is rewritten when merely the requested name changed, e.g. v0.0.1 -> latest).
# ---------------------------------------------------------------------------
RESOLVED=
if [ -z "${LEXIFTOOL_REFRESH:-}" ] \
   && [ -f "$DEST/include/lexiftool.h" ] && [ -f "$DEST/lib/liblexiftool.a" ] && [ -f "$STAMP" ]; then
    HAVE_RELEASE=$(sed -n 1p "$STAMP")
    HAVE_ASSET=$(sed -n 2p "$STAMP")
    HAVE_SHA256=$(sed -n 3p "$STAMP")
    if [ "$HAVE_RELEASE" = "$LEXIFTOOL_RELEASE" ]; then
        case "$LEXIFTOOL_RELEASE" in
            v[0-9]*)
                echo "lexiftool C API already at $DEST ($HAVE_ASSET); LEXIFTOOL_REFRESH=1 to refetch"
                exit 0
                ;;
        esac
        if ! resolve; then
            echo "lexiftool C API: cannot query the GitHub release API -- keeping $HAVE_ASSET at $DEST (offline?)"
            exit 0
        fi
    else
        resolve || {
            echo "fetch-lexiftool.sh: cannot query release '$LEXIFTOOL_RELEASE' of $LEXIFTOOL_REPO through the GitHub API" >&2
            exit 1
        }
    fi
    RESOLVED=1
    if [ "$ASSET" = "$HAVE_ASSET" ] && { [ -z "$API_DIGEST" ] || [ "$API_DIGEST" = "$HAVE_SHA256" ]; }; then
        printf '%s\n%s\n%s\n%s\n' "$LEXIFTOOL_RELEASE" "$HAVE_ASSET" "$HAVE_SHA256" "$TAG" > "$STAMP"
        echo "lexiftool C API at $DEST is up to date ($HAVE_ASSET); LEXIFTOOL_REFRESH=1 to refetch"
        exit 0
    fi
    echo "lexiftool C API at $DEST holds $HAVE_ASSET -- updating"
fi

if [ -z "$RESOLVED" ]; then
    resolve || {
        echo "fetch-lexiftool.sh: cannot query release '$LEXIFTOOL_RELEASE' of $LEXIFTOOL_REPO through the GitHub API" >&2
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
        echo "fetch-lexiftool.sh: sha256 mismatch for $ASSET" >&2
        echo "  pinned (LEXIFTOOL_SHA256_*): $PINNED_SHA256" >&2
        echo "  actual:                      $ACTUAL" >&2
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
printf '%s\n%s\n%s\n%s\n' "$LEXIFTOOL_RELEASE" "$ASSET" "$ACTUAL" "$TAG" > "$STAMP"

echo "lexiftool C API $TAG at $DEST ($ASSET):"
ls "$DEST" "$DEST/lib"
