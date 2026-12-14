#!/bin/sh
# The CLOWNSEC Player kit Moflex Studio builds "film's own app" CIAs from (its CIA tab, Player: CLOWNSEC):
#   clownsec_player.elf   the player built with -DSOLO_PLAYER (plays the films in its RomFS, romfs:/films)
#   player.rsf            makerom settings (Studio passes APP_TITLE / APP_PRODUCT_CODE / APP_UNIQUE_ID / APP_ROMFS)
#   banner.bcwav          the HOME Menu banner's jingle (Studio makes the banner picture itself)
#   kit.txt               the player build it is
# usage: tools/make_solo_kit.sh OUTDIR   -> OUTDIR/clownsec-player-kit-<build>.zip
set -e
cd "$(dirname "$0")/.."
OUT="$1"; [ -n "$OUT" ] || { echo "usage: $0 OUTDIR"; exit 1; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro} DEVKITARM=${DEVKITARM:-/opt/devkitpro/devkitARM}
TAG=$(app/buildnum.sh)
K=$(mktemp -d)
rm -rf app/build_solo                                  # from scratch: make wouldn't notice a new BUILD_TAG
make -C app -j8 TARGET=clownsec_solo BUILD=build_solo EXTRA_CFLAGS=-DSOLO_PLAYER BUILD_TAG="$TAG" >/dev/null
cp app/clownsec_solo.elf "$K/clownsec_player.elf"
cp app/cia_solo.rsf "$K/player.rsf"
# the jingle: bannertool's CWAV out of a banner made with it (the CBMD's CWAV offset is at 0x84)
tools/bin/bannertool makebanner -i app/banner.png -a app/banner_audio.wav -o "$K/b.bnr" >/dev/null
python3 -c "import struct,sys; d=open(sys.argv[1],'rb').read(); o=struct.unpack_from('<I',d,0x84)[0]; open(sys.argv[2],'wb').write(d[o:])" "$K/b.bnr" "$K/banner.bcwav"
rm "$K/b.bnr"
echo "$TAG" > "$K/kit.txt"
rm -f "$OUT/clownsec-player-kit-$TAG.zip"
(cd "$K" && zip -q -X "$OUT/clownsec-player-kit-$TAG.zip" clownsec_player.elf player.rsf banner.bcwav kit.txt)
rm -rf "$K"
echo "$OUT/clownsec-player-kit-$TAG.zip"
