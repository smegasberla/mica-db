#!/bin/sh
# MicaDB installer for Linux, macOS and the BSDs.
#
#   curl -fsSL https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/install.sh | sh
#
# MicaDB is built from source, so a C11 compiler and make are required.
# Options (each also has an environment variable):
#
#   --prefix DIR   install into DIR             PREFIX       (default /usr/local,
#                                                            or $HOME/.local when
#                                                            that is not writable)
#   --ref REF      branch or tag to download    MICA_REF     (default master)
#   --source DIR   install from a checkout      MICA_SRC
#   --repo URL     repository to download from  MICA_REPO
#   --keep         keep the downloaded sources  MICA_KEEP_SRC=1
#   -h, --help     show this text
set -eu

REPO=${MICA_REPO:-https://github.com/smegasberla/mica-db.git}
REF=${MICA_REF:-master}
SRC=${MICA_SRC:-}
PREFIX_ARG=${PREFIX:-}
KEEP=${MICA_KEEP_SRC:-0}
WORKDIR=""

say() { printf 'micadb-install: %s\n' "$*"; }
die() { printf 'micadb-install: %s\n' "$*" >&2; exit 1; }

usage() {
    cat <<'EOF'
usage: install.sh [--prefix DIR] [--ref REF] [--source DIR] [--repo URL] [--keep]

  --prefix DIR   install into DIR (default /usr/local, or $HOME/.local)
  --ref REF      branch or tag to download (default master)
  --source DIR   install from an existing checkout instead of downloading
  --repo URL     git repository to download from
  --keep         keep the downloaded sources
  -h, --help     show this text

  curl -fsSL https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/install.sh | sh
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) [ $# -ge 2 ] || die "--prefix needs a directory"; PREFIX_ARG=$2; shift 2 ;;
        --prefix=*) PREFIX_ARG=${1#--prefix=}; shift ;;
        --ref) [ $# -ge 2 ] || die "--ref needs a value"; REF=$2; shift 2 ;;
        --ref=*) REF=${1#--ref=}; shift ;;
        --source) [ $# -ge 2 ] || die "--source needs a directory"; SRC=$2; shift 2 ;;
        --source=*) SRC=${1#--source=}; shift ;;
        --repo) [ $# -ge 2 ] || die "--repo needs a URL"; REPO=$2; shift 2 ;;
        --repo=*) REPO=${1#--repo=}; shift ;;
        --keep) KEEP=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown option '$1' (try --help)" ;;
    esac
done

need() { command -v "$1" >/dev/null 2>&1 || die "$1 is required but was not found"; }
need make
if ! command -v cc >/dev/null 2>&1 && ! command -v gcc >/dev/null 2>&1 &&
   ! command -v clang >/dev/null 2>&1; then
    die "no C compiler found (cc, gcc or clang)"
fi

cleanup() {
    if [ -n "$WORKDIR" ] && [ "$KEEP" != 1 ]; then rm -rf "$WORKDIR" || true; fi
}
trap cleanup EXIT
trap 'exit 1' INT TERM

# ---------------------------------------------------------------------------
# Locate the sources: an explicit checkout, this checkout, or a download.
# ---------------------------------------------------------------------------
is_checkout() {
    [ -f "$1/Makefile" ] && [ -f "$1/include/mica.h" ] &&
        [ -f "$1/src/storage/mica_pager.c" ]
}

if [ -n "$SRC" ]; then
    is_checkout "$SRC" || die "$SRC does not look like a MicaDB checkout"
else
    self_dir=""
    case "$0" in
        */*) self_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd) ;;
    esac
    if [ -n "$self_dir" ] && is_checkout "$self_dir/.."; then
        SRC=$(CDPATH= cd -- "$self_dir/.." && pwd)
    elif is_checkout "."; then
        SRC=$(pwd)
    fi
fi

if [ -z "$SRC" ]; then
    WORKDIR=$(mktemp -d "${TMPDIR:-/tmp}/micadb-install.XXXXXX") ||
        die "cannot create a work directory"
    say "downloading $REPO ($REF)"
    if command -v git >/dev/null 2>&1; then
        git clone --quiet --depth 1 --branch "$REF" "$REPO" "$WORKDIR/src" ||
            die "git clone failed"
        SRC=$WORKDIR/src
    elif command -v curl >/dev/null 2>&1 && command -v tar >/dev/null 2>&1; then
        slug=$(printf '%s' "$REPO" | sed -e 's#^.*github\.com/##' -e 's#\.git$##')
        curl -fsSL "https://codeload.github.com/$slug/tar.gz/refs/heads/$REF" |
            tar xz -C "$WORKDIR" || die "download failed"
        SRC=$(find "$WORKDIR" -maxdepth 1 -type d -name 'mica-db*' | head -n 1)
        [ -n "$SRC" ] || die "unexpected archive layout"
    else
        die "git (or curl and tar) is required to download the sources"
    fi
fi

# ---------------------------------------------------------------------------
# Build.
# ---------------------------------------------------------------------------
say "building in $SRC"
make -C "$SRC" || die "build failed"

# ---------------------------------------------------------------------------
# Choose the prefix and install.
# ---------------------------------------------------------------------------
if [ -z "$PREFIX_ARG" ]; then
    if [ -d /usr/local ] && [ -w /usr/local ]; then
        PREFIX_ARG=/usr/local
    elif command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null; then
        PREFIX_ARG=/usr/local
    else
        PREFIX_ARG=${HOME:-/tmp}/.local
        say "/usr/local is not writable: installing into $PREFIX_ARG"
    fi
fi
PREFIX=$PREFIX_ARG

SUDO=""
if ! mkdir -p "$PREFIX" 2>/dev/null; then
    command -v sudo >/dev/null 2>&1 ||
        die "cannot create $PREFIX and sudo is unavailable"
    SUDO=sudo
    $SUDO mkdir -p "$PREFIX" || die "cannot create $PREFIX"
fi
if [ -z "$SUDO" ] && [ ! -w "$PREFIX" ]; then
    command -v sudo >/dev/null 2>&1 ||
        die "$PREFIX is not writable and sudo is unavailable"
    SUDO=sudo
fi

say "installing into $PREFIX"
$SUDO make -C "$SRC" install PREFIX="$PREFIX" || die "install failed"

# ---------------------------------------------------------------------------
# Verify.
# ---------------------------------------------------------------------------
[ -x "$PREFIX/bin/mica" ] || die "$PREFIX/bin/mica is missing after the install"
say "installed: $("$PREFIX/bin/mica" version)"

case "$PREFIX" in
    /usr | /usr/local) ;;
    *) say "note: $PREFIX/lib is not a default library path; link with -L$PREFIX/lib" ;;
esac

say "done - compile with: cc app.c -I$PREFIX/include -L$PREFIX/lib -lmica -lpthread"
