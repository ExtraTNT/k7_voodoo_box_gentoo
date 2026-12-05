#!/usr/bin/env bash
# Glide 2 + Glide 3 for the Voodoo 3 ("h3"), built from source into /usr/local.
# Run by bootstrap.sh; on its own:  doas bash glide/install-glide.sh [--force]
#
#   /usr/local/lib/libglide3.so.3  (+ libglide3x.so)  Glide 3 — newer games, own engine
#   /usr/local/lib/libglide.so.2   (+ libglide2x.so)  Glide 2 — older games (UT99, …)
#   /usr/local/include/glide3/, /usr/local/include/glide2/   headers
#   /usr/local/bin/texus2                                     texture converter
#
# No DRI.  Glide reaches the card through /dev/3dfx when it exists (module
# kernel/modules/3dfx, group video — no root needed), else through iopl() and
# /dev/mem as root (kernel/s2466.config allows both).
# Glide 3 drives the card directly (fullscreen, no X needed).  Glide 2 for
# the Voodoo 3 goes through X: it needs a running X server with DGA.
#
# Source: https://github.com/sezero/glide (3dfx's open-source release under the
# 3DFX GLIDE Source Code General Public License, kept building).
# Bump GLIDE_REV to update; nothing is rebuilt while REV + flags are unchanged.
set -Eeuo pipefail

GLIDE_URL=${GLIDE_URL:-https://github.com/sezero/glide.git}
GLIDE_REV=${GLIDE_REV:-2f226f0f9225ce8ee83e6a4a7042981e719d19ee}
OPTFLAGS=${OPTFLAGS:--O2 -march=athlon-mp -fomit-frame-pointer}
OPTFLAGS="$OPTFLAGS -ffast-math"
# the nasm objects carry no .note.GNU-stack, which marks the whole library
# "executable stack" — and glibc >= 2.41 refuses to dlopen() that (games
# load Glide with dlopen).  The code does not need it.
LDFLAGS="-Wl,-z,noexecstack"
PREFIX=/usr/local
SRC=/var/cache/s2466-glide
STAMP=$PREFIX/lib/s2466-glide.stamp

log() { printf '\e[1;33m>>>\e[0m glide: %s\n' "$*"; }
die() { printf '\e[1;31m!!!\e[0m glide: %s\n' "$*" >&2; exit 1; }
trap 'die "failed at line $LINENO: $BASH_COMMAND"' ERR

[[ $EUID -eq 0 ]] || die "run as root"
command -v nasm >/dev/null || die "nasm missing (dev-lang/nasm, in @s2466)"
[[ -f /usr/include/X11/extensions/Xxf86dga.h ]] \
  || die "libXxf86dga missing (x11-libs/libXxf86dga, in @s2466) — Glide 2 needs X DGA"

want="$GLIDE_REV $OPTFLAGS $LDFLAGS"
if [[ ${1:-} != --force && -f $STAMP && $(cat "$STAMP") == "$want" ]]; then
  log "up to date (${GLIDE_REV:0:12})"
  exit 0
fi

log "fetching ${GLIDE_REV:0:12}"
rm -rf "$SRC"
mkdir -p "$SRC"
git -C "$SRC" init -q
git -C "$SRC" fetch -q --depth 1 "$GLIDE_URL" "$GLIDE_REV"
git -C "$SRC" checkout -q FETCH_HEAD
# the makefiles want swlibs next to each tree (../../../swlibs); one copy
# each, since both compile its objects with their own defines
cp -a "$SRC/swlibs" "$SRC/glide3x/swlibs"
cp -a "$SRC/swlibs" "$SRC/glide2x/swlibs"
mkdir -p "$SRC/glide3x/swlibs/bin"                     # texus2 lands here

# non-DRI, x86 assembler triangle code, 3DNow! paths (checked at run time).
# Serial: the makefiles generate headers (fxinline.h) without declaring them
# as dependencies, so -j races.
mk() { nice -n 10 make -s -f Makefile.linux FX_GLIDE_HW=h3 USE_X86=1 USE_3DNOW=1 \
         OPTFLAGS="$OPTFLAGS" LDFLAGS="$LDFLAGS" "$@"; }

log "building Glide 3 (h3)"
(cd "$SRC/glide3x/h3/glide3/src" && mk TEXUS2=1 all)  # lib + texus2
log "building Glide 2 (h3)"
(cd "$SRC/glide2x/h3/glide/src" && mk glide2x)

install_lib() {   # dir with lib*.so.N.M + its symlinks
  local f
  for f in "$1"/lib*.so*; do
    if [[ -L $f ]]; then ln -sfn "$(readlink "$f")" "$PREFIX/lib/${f##*/}"
    else install -m755 "$f" "$PREFIX/lib/"; fi
  done
}
install_headers() {   # target dir, header files...
  local dst=$1; shift
  install -d "$dst"
  install -m644 "$@" "$dst/"
}

log "installing to $PREFIX"
install -d "$PREFIX/lib" "$PREFIX/bin"
install_lib "$SRC/glide3x/h3/lib"
install_lib "$SRC/glide2x/h3/lib"
g3=$SRC/glide3x/h3 g2=$SRC/glide2x/h3
install_headers "$PREFIX/include/glide3" \
  "$g3"/glide3/src/{glide.h,glidesys.h,glideutl.h,g3ext.h} "$g3/incsrc/sst1vid.h" "$SRC/swlibs/fxmisc/3dfx.h"
install_headers "$PREFIX/include/glide2" \
  "$g2"/glide/src/{glide.h,glidesys.h,glideutl.h} "$g2/incsrc/sst1vid.h" "$SRC/swlibs/fxmisc/3dfx.h"
texus=$(find "$SRC/glide3x/swlibs/bin" -type f -name 'texus2*' -perm -u+x 2>/dev/null | head -n1)
[[ -n $texus ]] && install -m755 "$texus" "$PREFIX/bin/texus2"

# make sure the loader looks in /usr/local/lib
if ! ldconfig -p | grep -q "$PREFIX/lib/libglide3.so.3"; then
  [[ -d /etc/ld.so.conf.d ]] && echo "$PREFIX/lib" > /etc/ld.so.conf.d/50-s2466-glide.conf
fi
ldconfig
ldconfig -p | grep -E 'libglide(3|2x|)\.so' | sed 's/^/    /'
for f in "$PREFIX"/lib/libglide3.so.3 "$PREFIX"/lib/libglide.so.2; do
  readelf -lW "$(readlink -f "$f")" | grep -q 'GNU_STACK.*RWE' && die "$f still wants an executable stack"
done
echo "$want" > "$STAMP"
log "done"
