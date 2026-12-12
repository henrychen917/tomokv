#!/bin/bash
# splitout: unit programs that link the server objects use the split executor (ExLoop) and FLIP
# (the controller, fingerprints, the maneuver) as their harness and subjects. The default build
# compiles those out, so these programs are split-build programs: they are built against the
# tomokv-split objects in a split-configured copy of this tree (its own build/ directory, so the
# Makefile's build/... unit rules apply unchanged), and the produced programs are copied back to
# the same paths under this tree's build/. Object files never cross between the two trees, and
# the split intermediates core-concurrency-mdbqsbr-asan/-tsan stay in the copy: the default tree
# builds its own (strict/regression rows), core-concurrency-unit carries the split one.
#
#   tools/split_units.sh build [make -j/-k options] TARGET...   sync the copy, build, copy back
#   tools/split_units.sh build-local [make options] TARGET... keep outputs in the split copy
#   tools/split_units.sh fresh TARGET                           make -q TARGET in the copy
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
COPY=$ROOT/build/split-units
mkdir -p "$ROOT/build"
exec 9>"$ROOT/build/.split-units.lock"
flock 9
MAKE_ARGS=(TOMO_SPLIT_BUILD=1 TOMO_SPLIT_TREE=1 BUILD_ROOT=build
           "TOMO_INFO_GIT_SHA1=${TOMO_INFO_GIT_SHA1:-$(git -C "$ROOT" rev-parse --short=8 HEAD 2>/dev/null || echo 00000000)}"
           "TOMO_INFO_GIT_DIRTY=${TOMO_INFO_GIT_DIRTY:-$(git -C "$ROOT" diff --quiet -- src Makefile && echo 0 || echo 1)}")
case "${1:-}" in
  build|build-local)
    action=$1
    shift
    mkdir -p "$COPY/build"
    # The copy's own build/ (and nothing under docs or .git) survives the sync.
    rsync -a --delete --exclude /build --exclude /docs --exclude /.git "$ROOT/" "$COPY/" || exit 2
    # Only explicit executable targets may leave the copy. In particular, never copy
    # the candidate, linker scripts, layout files, or implicit build prerequisites.
    targets=()
    for arg in "$@"; do
      case "$arg" in build/*) targets+=("$arg");; esac
    done
    make -C "$COPY" "${MAKE_ARGS[@]}" "$@"
    rc=$?
    # Some rows compare default and split fixtures under the same target name.
    # Their split fixture must stay here; replacing the default loses a runtime arm.
    [ "$action" != build-local ] || exit "$rc"
    # Aggregate unit goals explicitly request their executable children too. Query
    # their dependency graph without building; stop at each executable boundary.
    database=$(mktemp "$COPY/build/.unit-targets.XXXXXX") || exit 2
    make -C "$COPY" "${MAKE_ARGS[@]}" -qp "$@" >"$database" 2>/dev/null
    mapfile -t outputs < <(cd "$COPY" && python3 tools/split_unit_outputs.py "${targets[@]}" <"$database")
    rm -f "$database"
    for file in "${outputs[@]}"; do
      case "$file" in build/tomokv|build/tomokv-split|*..*) echo "refusing copy-back: $file" >&2; exit 2;; esac
      [ -f "$COPY/$file" ] && [ -x "$COPY/$file" ] || continue
      mkdir -p "$ROOT/$(dirname "$file")" && cp -p "$COPY/$file" "$ROOT/$file" || exit 2
    done
    exit "$rc";;
  fresh)
    [ $# -eq 2 ] || { echo 'usage: tools/split_units.sh fresh TARGET' >&2; exit 2; }
    exec make -C "$COPY" "${MAKE_ARGS[@]}" -q "$2";;
  *)
    sed -n '2,13p' "$0" >&2
    exit 2;;
esac
