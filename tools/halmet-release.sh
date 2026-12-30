#!/usr/bin/env bash
#
# HALMET one-shot release: preflight -> version bump -> tag -> push.
# Pushing the tag triggers .github/workflows/halmet-deploy.yml, which builds
# firmware versioned from the tag and deploys UI + firmware to GitHub Pages.
#
# Usage:
#   tools/halmet-release.sh patch|minor|major [--dry-run]
#
# A release commits exactly one halmet-owned file (.halmet-fw-version)
# recording the firmware version, then tags that commit. The tag marks the
# release; the manifest decides the firmware version:
#   - firmware release (diff since the last tag touches firmware files):
#     the new tag version (v0.1.1 -> 0.1.1)
#   - web-only release (UI/tools/docs/CI/iOS shell only - the halmet-ble
#     profile embeds no web assets): the PREVIOUS firmware version is kept,
#     so web iterations don't force fw bumps and the OTA flow correctly
#     reports the board as up to date instead of offering a re-flash.
# Core files are never modified (patch_core.py injects our deltas at build
# time), so the purity gate below stays meaningful.
#
# Ground rules enforced at preflight:
#   - runs on the halmet branch
#   - no uncommitted changes to TRACKED files (untracked files are fine,
#     e.g. the personal next-steps.md; skip-worktree build patches are
#     invisible to git and never block a release)
#   - local halmet is not behind origin/halmet
#   - every file OUTSIDE the halmet-owned allowlist is byte-identical to
#     upstream/master (core stays pristine - the build-time patch_core.py
#     injects our deltas, so committed core never changes)
#
# Version base: the latest HALMET v* tag that is not part of upstream's
# history (wellenvogel's own tags are excluded). With no tags yet the base
# is 0.0.0, so the first `minor` release is v0.1.0.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

BRANCH="halmet"
# Paths outside this allowlist must be identical to upstream.
HALMET_ALLOWLIST='^(lib/halmet|ios/|tools/|\.vscode/|\.halmet-fw-version|\.github/workflows/halmet-deploy\.yml)'
ACTIONS_URL="https://github.com/lyuzashi/esp32-nmea2000-halmet/actions/workflows/halmet-deploy.yml"
PAGES_URL="https://lyuzashi.github.io/esp32-nmea2000-halmet/"

fail() { echo; echo "RELEASE ABORTED: $*" >&2; exit 1; }
info() { echo "==> $*"; }
warn() { echo "WARNING: $*" >&2; }
usage() { echo "usage: tools/halmet-release.sh patch|minor|major [--dry-run]" >&2; }

BUMP=""
DRY=0
for arg in "$@"; do
  case "$arg" in
    patch|minor|major) BUMP="$arg" ;;
    --dry-run) DRY=1 ;;
    -h|--help) usage; exit 0 ;;
    *) usage; exit 2 ;;
  esac
done
[ -n "$BUMP" ] || { usage; exit 2; }

# ------------------------------------------------------- remote detection
# By URL, not by name: the fork remote is the one pointing at
# lyuzashi/esp32-nmea2000-halmet; upstream is wellenvogel/esp32-nmea2000.
# Works with any naming (this repo: origin/upstream; other setups may call
# the fork "halmet" and upstream "origin"). Override with the HALMET_REMOTE
# / HALMET_UPSTREAM_REMOTE environment variables if your URLs differ.
detect_remote() {
  # git remote -v lines look like:  name<TAB>url (fetch)  ->  name=$1, url=$2, (fetch)=$3
  git remote -v | awk -v p="$1" '$3 == "(fetch)" && index($0, p) { print $1; exit }'
}
REMOTE="${HALMET_REMOTE:-}"
if [ -z "$REMOTE" ]; then
  REMOTE="$(detect_remote 'lyuzashi/esp32-nmea2000-halmet')"
fi
[ -n "$REMOTE" ] || fail "cannot find the fork remote (lyuzashi/esp32-nmea2000-halmet) - set HALMET_REMOTE=<name>"
UPREMOTE="${HALMET_UPSTREAM_REMOTE:-}"
if [ -z "$UPREMOTE" ]; then
  UPREMOTE="$(detect_remote 'wellenvogel/esp32-nmea2000')"
fi
UPSTREAM_REF=""
if [ -n "$UPREMOTE" ]; then UPSTREAM_REF="$UPREMOTE/master"; fi

# ---------------------------------------------------------------- preflight
info "preflight ($BUMP bump$( [ "$DRY" = 1 ] && echo ', DRY RUN' ))"
info "fork remote:   $REMOTE ($(git remote get-url "$REMOTE"))"
if [ -n "$UPREMOTE" ]; then
  info "upstream remote: $UPREMOTE ($(git remote get-url "$UPREMOTE"))"
else
  warn "no upstream remote found - purity check and tag filter will be skipped"
fi

CUR="$(git rev-parse --abbrev-ref HEAD)"
[ "$CUR" = "$BRANCH" ] || fail "release must run on '$BRANCH' (currently on '$CUR')"

git update-index -q --refresh 2>/dev/null || true
git diff --quiet || fail "uncommitted changes to tracked files - commit or stash first"
git diff --cached --quiet || fail "staged changes - commit them first"
info "tracked tree clean (untracked files ignored)"

info "fetching $REMOTE ..."
git fetch "$REMOTE" --quiet || fail "cannot reach $REMOTE - are you online?"
if git rev-parse -q --verify "refs/remotes/$REMOTE/$BRANCH" >/dev/null; then
  git merge-base --is-ancestor "refs/remotes/$REMOTE/$BRANCH" HEAD \
    || fail "local $BRANCH is behind $REMOTE/$BRANCH - pull/rebase first"
  info "$REMOTE/$BRANCH is an ancestor of HEAD (local ahead is fine)"
else
  info "$REMOTE/$BRANCH does not exist yet - the push will create it"
fi

# Core purity: everything outside the halmet allowlist must equal upstream.
HAVE_UPSTREAM=1
if [ -n "$UPREMOTE" ] && git fetch "$UPREMOTE" --quiet 2>/dev/null && git rev-parse -q --verify "$UPSTREAM_REF" >/dev/null; then
  info "checking the committed tree against $UPSTREAM_REF ..."
  OFFENDERS="$(git diff --name-only "$UPSTREAM_REF" HEAD | grep -vE "$HALMET_ALLOWLIST" || true)"
  [ -z "$OFFENDERS" ] || fail "these files differ from upstream and are not halmet-owned:\n$OFFENDERS"
  info "core pristine: no non-halmet file differs from upstream"
else
  HAVE_UPSTREAM=0
  warn "upstream not reachable - skipping the core-purity check and the upstream-tag filter"
fi

# ------------------------------------------------------------- version math
info "computing the next version ..."
FILTERED=""
while IFS= read -r t; do
  [ -n "$t" ] || continue
  if [ "$HAVE_UPSTREAM" = 1 ]; then
    # exclude tags belonging to upstream's history, and tags not reachable
    # from HEAD (stale/deleted-lineage tags)
    git merge-base --is-ancestor "$t" "$UPSTREAM_REF" 2>/dev/null && continue
    git merge-base --is-ancestor "$t" HEAD 2>/dev/null || continue
  fi
  FILTERED="${FILTERED}${t}"$'\n'
done < <(git tag -l 'v*')
LAST_TAG="$(printf '%s' "$FILTERED" | sort -V | tail -1 || true)"

if [ -n "$LAST_TAG" ]; then
  BASE="${LAST_TAG#v}"
  info "latest HALMET tag: $LAST_TAG (base $BASE)"
else
  BASE="0.0.0"
  info "no HALMET release tags yet - base 0.0.0 (the first 'minor' release is v0.1.0)"
fi

[[ "$BASE" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] \
  || fail "base version '$BASE' (from tag '$LAST_TAG') is not X.Y.Z - fix or delete that tag first"

MAJOR="${BASE%%.*}"; REST="${BASE#*.}"
MINOR="${REST%%.*}"; PATCH="${REST#*.}"
case "$BUMP" in
  patch) PATCH=$((PATCH + 1)) ;;
  minor) MINOR=$((MINOR + 1)); PATCH=0 ;;
  major) MAJOR=$((MAJOR + 1)); MINOR=0; PATCH=0 ;;
esac
NEXT="v${MAJOR}.${MINOR}.${PATCH}"
FW="${NEXT#v}"

# --------------------------------------------- firmware version decision
# Not every release needs a new firmware version: when the diff since the
# last tag only touches web-only paths, the release keeps the PREVIOUS
# firmware version (recorded in .halmet-fw-version, which the deploy
# workflow prefers over the tag name). The manifest is committed BEFORE the
# tag so the tag's tree carries it.
FW_MANIFEST=".halmet-fw-version"
# Paths whose changes never reach the firmware binary. Conservative: anything
# not listed here counts as a firmware change.
FW_WEB_ONLY='^(lib/halmetWeb/|lib/halmettask/web/|lib/halmettask/docs/|ios/|tools/|\.github/|\.vscode/|\.halmet-fw-version|[^/]+\.md$)'
if [ -z "$LAST_TAG" ]; then
  FW_KIND="firmware"        # first release: everything is new
  FW_VER="$FW"
else
  FW_CHANGES="$(git diff --name-only "${LAST_TAG}..HEAD" | grep -cvE "$FW_WEB_ONLY" || true)"
  if [ "$FW_CHANGES" -gt 0 ]; then
    FW_KIND="firmware"
    FW_VER="$FW"
  else
    FW_KIND="web-only"
    if [ -f "$FW_MANIFEST" ]; then
      FW_VER="$(tr -d '[:space:]' < "$FW_MANIFEST")"
    fi
    [ -n "$FW_VER" ] || FW_VER="${LAST_TAG#v}"
  fi
fi
info "release $NEXT: $FW_KIND - firmware version $FW_VER (bin halmet-ble-${FW_VER}-update.bin)"

# ------------------------------------------------------------ tag handling
SKIP_TAG=0
if git rev-parse -q --verify "refs/tags/$NEXT" >/dev/null; then
  if [ "$(git rev-list -n1 "$NEXT")" = "$(git rev-parse HEAD)" ]; then
    info "tag $NEXT already exists at HEAD - retrying the push only"
    SKIP_TAG=1
  else
    fail "tag $NEXT already exists at a different commit - pick a different bump or delete the stale tag"
  fi
fi

# ------------------------------------------------------------------ action
if [ "$DRY" = 1 ]; then
  echo
  info "DRY RUN - nothing was changed. Would:"
  if [ "$SKIP_TAG" = 0 ]; then
    echo "    printf '$FW_VER' > $FW_MANIFEST && git add + commit (release manifest)"
    echo "    git tag -a $NEXT -m \"HALMET release $NEXT (firmware $FW_VER, $FW_KIND)\""
  fi
  echo "    git push $REMOTE $BRANCH"
  echo "    git push $REMOTE $NEXT   (triggers the deploy workflow)"
  echo
  echo "    watch: $ACTIONS_URL"
  echo "    live:  $PAGES_URL"
  exit 0
fi

if [ "$SKIP_TAG" = 0 ]; then
  printf '%s\n' "$FW_VER" > "$FW_MANIFEST"
  git add "$FW_MANIFEST"
  git commit -q -m "HALMET: release manifest - $NEXT (firmware $FW_VER, $FW_KIND release)" -m "Co-authored-by: OpenCode <opencode@opencode.ai>"
  info "recorded firmware version $FW_VER in $FW_MANIFEST"
  git tag -a "$NEXT" -m "HALMET release $NEXT (firmware $FW_VER, $FW_KIND)"
  info "created annotated tag $NEXT"
fi
info "pushing $BRANCH ..."
git push "$REMOTE" "$BRANCH"
info "pushing tag $NEXT - this triggers the deploy ..."
git push "$REMOTE" "$NEXT"

cat <<EOF

Released $NEXT ($FW_KIND release, firmware $FW_VER).
  watch the build:    $ACTIONS_URL
  when green, live:   $PAGES_URL
EOF
if [ "$FW_KIND" = "web-only" ]; then
  cat <<EOF
  Web-only release: the board already runs firmware $FW_VER - the Update tab
  will say so. The new UI is live on Pages immediately.
EOF
else
  echo "  the Update tab will offer firmware $FW_VER over BLE."
fi
