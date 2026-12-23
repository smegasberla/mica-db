#!/bin/sh
# Removes what install.sh installed.
#
#   curl -fsSL https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/uninstall.sh | sh
#
#   --prefix DIR   the prefix that was installed into   (PREFIX, default /usr/local)
#   -h, --help     show this text
set -eu

PREFIX_ARG=${PREFIX:-/usr/local}

say() { printf 'micadb-uninstall: %s\n' "$*"; }
die() { printf 'micadb-uninstall: %s\n' "$*" >&2; exit 1; }

usage() {
    cat <<'EOF'
usage: uninstall.sh [--prefix DIR]

  --prefix DIR   the prefix that was installed into (default /usr/local)
  -h, --help     show this text

  curl -fsSL https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/uninstall.sh | sh
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) [ $# -ge 2 ] || die "--prefix needs a directory"; PREFIX_ARG=$2; shift 2 ;;
        --prefix=*) PREFIX_ARG=${1#--prefix=}; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown option '$1' (try --help)" ;;
    esac
done

PREFIX=$PREFIX_ARG
SUDO=""
if [ -d "$PREFIX" ] && [ ! -w "$PREFIX" ]; then
    command -v sudo >/dev/null 2>&1 ||
        die "$PREFIX is not writable and sudo is unavailable"
    SUDO=sudo
fi

removed=0
for f in lib/libmica.a lib/libmica.so lib/libmica.dylib include/mica.h bin/mica; do
    if [ -e "$PREFIX/$f" ]; then
        $SUDO rm -f "$PREFIX/$f" || die "cannot remove $PREFIX/$f"
        say "removed $PREFIX/$f"
        removed=$((removed + 1))
    fi
done

if [ "$(uname -s)" = "Linux" ] && command -v ldconfig >/dev/null 2>&1; then
    $SUDO ldconfig 2>/dev/null || true
fi

if [ "$removed" -eq 0 ]; then
    say "nothing to remove under $PREFIX"
else
    say "removed $removed file(s) from $PREFIX"
fi
