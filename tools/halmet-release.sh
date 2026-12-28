#!/usr/bin/env bash
#
# HALMET one-shot release: preflight -> version bump -> tag -> push -> dispatch.
# The tag is the version marker; the deploy itself is driven by a
# workflow_dispatch run of .github/workflows/halmet-deploy.yml on the branch
# (the github-pages environment's branch policy accepts branch refs but
# never tags, so tag pushes can no longer trigger the deploy). The script
# fires the dispatch via gh when available, else prints manual steps.
#
# Usage:
#   tools/halmet-release.sh patch|minor|major [--dry-run]
#
# Modifies NO files - not core, not halmet's own. The git tag is the single
# source of truth for the firmware version (CI derives it: v0.1.1 -> 0.1.1),
# so a release is purely checks + tag + push.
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
HALMET_ALLOWLIST='^(lib/halmet|ios/|tools/|\.vscode/|\.github/workflows/halmet-deploy\.yml)'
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
info "next version: $NEXT (firmware '$FW', bin halmet-ble-${FW}-update.bin)"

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
    echo "    git tag -a $NEXT -m \"HALMET release $FW\""
  fi
  echo "    git push $REMOTE $BRANCH"
  echo "    git push $REMOTE $NEXT   (version marker)"
  echo "    gh workflow run halmet-deploy.yml --ref $BRANCH -f version=$FW"
  echo "    (no gh: Actions -> Run workflow -> branch $BRANCH, version=$FW)"
  echo
  echo "    watch: $ACTIONS_URL"
  echo "    live:  $PAGES_URL"
  exit 0
fi

if [ "$SKIP_TAG" = 0 ]; then
  git tag -a "$NEXT" -m "HALMET release $FW"
  info "created annotated tag $NEXT"
fi
info "pushing $BRANCH ..."
git push "$REMOTE" "$BRANCH"
info "pushing tag $NEXT (version marker - deploys are dispatch-driven) ..."
git push "$REMOTE" "$NEXT"

if command -v gh >/dev/null 2>&1 && gh auth status >/dev/null 2>&1; then
  info "triggering the deploy workflow via gh ..."
  if gh workflow run halmet-deploy.yml --ref "$BRANCH" -f version="$FW"; then
    info "dispatched - watch: $ACTIONS_URL"
  else
    warn "gh trigger failed - run manually: $ACTIONS_URL (Run workflow, branch $BRANCH, version $FW)"
  fi
else
  cat <<EOF

Tag $NEXT pushed. No authenticated gh CLI here - trigger the deploy manually:
  1. open $ACTIONS_URL
  2. "Run workflow" -> branch: $BRANCH -> version input: $FW
When green, live: $PAGES_URL
The Update tab will offer firmware $FW over BLE.
EOF
fi
