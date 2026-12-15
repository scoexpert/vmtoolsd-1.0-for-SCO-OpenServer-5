#!/bin/sh
#
# Build the vmtoolsd-sco VOLs distribution, the native package that
# custom -i -z installs.
#
# Run on the SCO build server, where CDMT lives. Needs mkvol.sh from
# /user2/sco/sco-vols/bin.
#
# The package carries a control script (mkvol.sh -s), because the daemon needs
# more than files in place: an init script under /etc/init.d with its rc links,
# a hook directory that CDMT cannot carry because it ships empty, and the
# daemon started and stopped. See packaging/ccs.
#
# It ships the ACPI patcher script, never a patched SCO Driver.a: that file is
# Xinuos's property and must not be redistributed. The script does the four
# changes itself on the box it runs on.

set -e

# Root's umask on the build box is 0077, and a non-login shell never reads
# /etc/profile, where SCO sets it to 022. Anything built and tarred here comes
# out unreadable to every user but root unless this is set.
umask 022

VERSION=1.0
CODE=VMTOOLSD
VENDOR=Scoexpert
DESC="Scoexpert vmtoolsd-sco, VMware guest tools"

SRC=${SRC:-/u1/vmtoolsd-vols/src}
STAGE=${STAGE:-/u1/vmtoolsd-vols/stage}
OUT=${OUT:-/u1/vols/$CODE}
MKVOL=${MKVOL:-/u1/mkvol.sh}

# The source files, as they sit in the repository. Sizes are in the comments
# so a mismatch against a rebuilt package is easy to spot.
BIN=$SRC/vmtoolsd-sco                 # 14440
INIT=$SRC/vmtoolsd-sco.init           # 1388
ACPI=$SRC/patch-uapm.pl               # 5383
# acpiprobe.c ships as documentation: it is the probe that established which
# four changes the ACPI power-off needs, and it is useful to have on the box
# next to the patcher.
DOCS="$SRC/README.md $SRC/LICENSE $SRC/ACPI.md $SRC/POWEROPS.md $SRC/acpiprobe.c"
CCS=${CCS:-$SRC/ccs}

for f in "$BIN" "$INIT" "$ACPI" "$CCS" "$MKVOL"; do
	[ -r "$f" ] || { echo "build-vols.sh: missing $f" >&2; exit 2; }
done

rm -rf "$STAGE"
mkdir -p "$STAGE/etc" "$STAGE/sbin" "$STAGE/share/doc/vmtoolsd-sco"

# etc/vmtoolsd-sco.init is exported to /usr/local/etc and the control script
# copies it to /etc/init.d/vmtoolsd-sco. It keeps the .init suffix here to
# make clear it is not itself an init script in place.
cp "$INIT" "$STAGE/etc/vmtoolsd-sco.init"
cp "$BIN"  "$STAGE/sbin/vmtoolsd-sco"

# Renamed on the way in, so that what lands on the default PATH says what it
# belongs to rather than being a bare patch-uapm.pl.
cp "$ACPI" "$STAGE/sbin/vmtoolsd-sco-acpi-patch"

for d in $DOCS; do
	[ -r "$d" ] && cp "$d" "$STAGE/share/doc/vmtoolsd-sco/"
done

# Exports: the daemon, the patcher and the init script. The documentation
# stays inside the component, where custom -r takes it away again.
EXPORTS=/tmp/vmtoolsd-vols-exports.$$
{
	echo ./etc/vmtoolsd-sco.init
	echo ./sbin/vmtoolsd-sco
	echo ./sbin/vmtoolsd-sco-acpi-patch
} > "$EXPORTS"

rm -rf "$OUT"
mkdir -p "$OUT"

# Modes are normalised here, unlike openssh-sco: nothing in this tree is
# setuid, so 0755/0644 bin:bin is exactly right.
/bin/sh "$MKVOL" -c "$CODE" -V "$VERSION" -v "$VENDOR" -t "$STAGE" \
	-d "$DESC" -e "$EXPORTS" -o "$OUT" -s "$CCS"

rm -f "$EXPORTS"

echo "built: $OUT/archives/TAPE"
ls -l "$OUT/archives/TAPE"/VOL.000.* 2>/dev/null | grep -v '\.files$' | grep -v '\.sum$'
