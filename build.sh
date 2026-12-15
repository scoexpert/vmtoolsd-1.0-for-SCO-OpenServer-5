#!/bin/sh
#
# build.sh - build vmtoolsd-sco on an OpenServer 5 box.
#
# Runs ON the SCO box, in a writable directory. Written for the original
# Bourne shell that OpenServer ships as /bin/sh, so backticks rather than
# $(...), which that shell rejects outright.
#
# The stock /usr/gnu/bin/gcc 2.95.3 is enough; there is no C99 in here and no
# gnulib. GCC 3.4.6 works too. Set CC to choose.
#
#   sh build.sh                 build into ./install
#   CC=/usr/local/bin/gcc-3.4.6 sh build.sh

set -e

# Root's umask on the build box is 0077, and a non-login shell never reads
# /etc/profile, where SCO sets it to 022. Anything built and tarred here comes
# out unreadable to every user but root unless this is set.
umask 022

PATH=/usr/gnu/bin:/usr/ccs/bin:/usr/bin:/bin
export PATH

CC=${CC-gcc}
CFLAGS=${CFLAGS--O2 -Wall}
LIBS="-lsocket -lnsl"

SRCDIR=`dirname $0`
cd "$SRCDIR"
SRCDIR=`pwd`

INSTALL=$SRCDIR/install

echo "vmtoolsd-sco: building with $CC"
$CC --version 2>&1 | head -1 || true

for f in vmtoolsd-sco.c bdoor.s; do
	if [ ! -f "$f" ]; then
		echo "build.sh: $f missing; run this from the source tree" >&2
		exit 1
	fi
done

rm -rf "$INSTALL"
mkdir -p "$INSTALL/sbin" "$INSTALL/etc/vmtoolsd" "$INSTALL/etc/init.d" "$INSTALL/share/man/man8"

$CC $CFLAGS vmtoolsd-sco.c bdoor.s -o "$INSTALL/sbin/vmtoolsd-sco" $LIBS
strip "$INSTALL/sbin/vmtoolsd-sco" 2>/dev/null || true
chmod 755 "$INSTALL/sbin/vmtoolsd-sco"

cp vmtoolsd-sco.init "$INSTALL/etc/init.d/vmtoolsd-sco"
chmod 755 "$INSTALL/etc/init.d/vmtoolsd-sco"

if [ -f acpi/patch-uapm.pl ]; then
	mkdir -p "$INSTALL/sbin"
	cp acpi/patch-uapm.pl "$INSTALL/sbin/vmtoolsd-sco-acpi-patch"
	chmod 755 "$INSTALL/sbin/vmtoolsd-sco-acpi-patch"
fi

echo
echo "Built:"
ls -l "$INSTALL/sbin/vmtoolsd-sco"
echo
echo "Install with:"
echo "  cp $INSTALL/sbin/vmtoolsd-sco /usr/local/sbin/"
echo "  cp $INSTALL/etc/init.d/vmtoolsd-sco /etc/init.d/vmtoolsd-sco"
echo "  chmod 755 /etc/init.d/vmtoolsd-sco; chown root:sys /etc/init.d/vmtoolsd-sco"
echo "  ln -s /etc/init.d/vmtoolsd-sco /etc/rc2.d/S99vmtoolsd-sco"
echo "  ln -s /etc/init.d/vmtoolsd-sco /etc/rc0.d/K01vmtoolsd-sco"
echo "  mkdir -p /usr/local/etc/vmtoolsd"
echo
echo "Host-initiated power off also needs the uapm ACPI patch; see ACPI.md."
