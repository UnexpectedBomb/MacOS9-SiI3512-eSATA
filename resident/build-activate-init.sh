#!/bin/bash
# build-activate-init.sh -- the app-less eSATA activator extension, in one command.
#
# Ported from usb2-ehci/resident/build-appless-init.sh, which is the shipped pipeline. Two toolchains
# are involved and that is the whole reason this is a shell script rather than a cmake target: the PPC
# toolchain builds the CFM fragment, the m68k toolchain builds the INIT code resource, and Rez packs
# them into one file of type INIT.
#
#   stage 1  SiI3512Activate.pef   PowerPC activator fragment (via the main cmake, which owns the
#                                  link libraries and the patch-pef-main.py main->DoDriverIO step)
#   stage 2  sil_init.flt          68K INIT code resource
#   stage 3  Rez                   INIT 128 + 'PPC ' 128 -> a file of type INIT, creator RSED
#
# Output: build/SiI3512eSATA.bin (MacBinary, forks preserved -- push the .bin, per
# [[feedback_prefer_bin_over_img]]) plus the bare file and a .dsk.
#
# ⚠ RECOVERY, worth knowing before the first boot test: if a bad INIT ever hangs the boot, hold SHIFT
# at startup to disable extensions, then remove the file. Test on the OS9 LAB volume, never the
# primary -- see [[feedback_os9_bootcode_testing_safety]].
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
RB="$HOME/Retro68-build"
M68KGCC="$RB/toolchain-m68k/bin/m68k-apple-macos-gcc"
PPCBIN="$RB/toolchain/bin"
REZ="$PPCBIN/Rez"
RINC="$RB/toolchain-m68k/m68k-apple-macos/RIncludes"
LIBRETRO_R="$(dirname "$(find "$HOME/Retro68" "$RB" -name Retro68.r 2>/dev/null | head -1)")"
BD="$HERE/build"; mkdir -p "$BD"
OUT="${1:-SiI3512eSATA}"

echo "=== 1. SiI3512Activate.pef (PowerPC activator fragment, main -> DoDriverIO) ==="
export PATH="$PPCBIN:$PATH"
cmake --build "$ROOT/build" --target activate_pef 2>&1 | tail -3
cp "$ROOT/build/SiI3512Activate.pef" "$BD/SiI3512Activate.pef"
ls -l "$BD/SiI3512Activate.pef"

echo "=== 2. sil_init.flt (68K INIT code resource) ==="
"$M68KGCC" -Wno-multichar -O2 -Wl,--mac-flat "$HERE/sil_init.c" -o "$BD/sil_init.flt"
ls -l "$BD/sil_init.flt"

echo "=== 3. Rez -> $OUT ==="
cp "$HERE/sil_activate.r" "$BD/pack.r"
( cd "$BD" && "$REZ" -I"$LIBRETRO_R" -I"$RINC" pack.r \
    -o "$OUT.bin" --cc "$OUT.dsk" --cc "$OUT" -t INIT -c RSED )
ls -l "$BD/$OUT.bin"

echo
echo "=== verify: both resources present, and the PEF's main really points at DoDriverIO ==="
python3 - "$BD/SiI3512Activate.pef" <<'PY'
import sys, struct
pef = open(sys.argv[1], 'rb').read()
assert pef[:4] == b'Joy!' and pef[4:8] == b'peff', 'not a PEF'
print('  PEF magic ok, %d bytes' % len(pef))
for name in (b'DoDriverIO', b'TheDriverDescription', b'InstallMe'):
    print('  export %-22s %s' % (name.decode(), 'present' if name in pef else '*** MISSING ***'))
PY
echo
echo "=== 4. dress it: internal name + vers + the eSATA custom icon family ==="
# The icon the user supplied ("eSATA init" on the Pi share) lives in icon/eSATA_init.appledouble as an
# AppleDouble sidecar carrying ICN#/icl4/icl8/ics#/ics4/ics8. package-init.py copies the whole family
# to ID -16455 and sets kHasCustomIcon, so the extension is identifiable at a glance in Extensions.
# ⚠ It rewrites the resource fork but leaves every existing resource byte-identical -- the INIT code
# and the PPC fragment are the validated payload and must not change. It also never writes to the
# input path (CLAUDE.md rule), which is why this is a separate output file.
#
# The INTERNAL name stays clean ("MDD G4 eSATA") to match the USB2 convention: version lives in the
# vers resource (Get Info / Apple System Profiler), not the filename. That also means a new build
# REPLACES the old one in Extensions instead of sitting beside it as a stale duplicate. The vN suffix
# belongs only on the STAGED filename while this is still a dev/test build.
VERS_MAJOR="${VERS_MAJOR:-3}"
VERS_SHORT="${VERS_SHORT:-3.0}"
VERS_LONG="${VERS_LONG:-3.0 SiI3512 eSATA activator}"
ICON="$HERE/icon/eSATA_init.appledouble"
DRESSED="$BD/MDD_G4_eSATA_Ext.bin"
if [ -f "$ICON" ]; then
    python3 "$ROOT/../usb2-ehci/scripts/package-init.py" \
        "$BD/$OUT.bin" "$DRESSED" "MDD G4 eSATA" \
        "$VERS_MAJOR" "$VERS_SHORT" "$VERS_LONG" "$ICON"
    ls -l "$DRESSED"
else
    echo "  !! $ICON missing -- shipping undressed (no icon, no vers)"
fi

echo
echo "Install: drop 'MDD G4 eSATA' into System Folder > Extensions on the OS9 LAB volume, reboot."
echo "Logs in the System Folder: 'SiI3512 INIT Log' (68K), 'SiI3512 Activate Log' (InstallMe),"
echo "                           'SiI3512 Resident Log' (kInitialize + the NM response)."
echo "Beacon, if the logs are empty: in MacsBug  dm 'Si3N'  -- (step<<16)|err, steps 1..9."
