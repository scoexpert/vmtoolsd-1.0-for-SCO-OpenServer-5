#!/usr/bin/perl
#
# patch-uapm.pl - make OpenServer 5.0.7 power off through ACPI.
#
# Runs on the SCO box with the stock perl 5.8.8. Written to 5.8 syntax, so no
# defined-or and no say.
#
# Four changes, described in ACPI.md:
#   sdevice.d/pwr    enable the power management driver. It defines
#                    pm_qmaxdepth and pm_qflush, which uapm needs; without it
#                    the relink fails with unresolved symbols.
#   sdevice.d/uapm   enable the APM driver. A stock 5.0.7 ships it disabled,
#                    so the two edits below are linked into nothing at all and
#                    change no behaviour whatever.
#   Driver.a         the APM Set Power State call in uapm_pwrdown becomes an
#                    ACPI sleep write, in the same 22 bytes
#   space.c          uapm_offstates[AD_HALT] becomes APMPWR_OFF so the halt
#                    path reaches the driver at all
#
# The Driver.a edit is located by byte signature, not by a fixed offset, and
# refuses to act unless the signature appears exactly once.
#
# Usage:  patch-uapm.pl [--dry-run] [--revert] [--dir /etc/conf/pack.d/uapm]

use strict;
use warnings;

my $dir     = '/etc/conf/pack.d/uapm';
my $dry     = 0;
my $revert  = 0;

while (@ARGV) {
    my $a = shift @ARGV;
    if    ($a eq '--dry-run') { $dry = 1 }
    elsif ($a eq '--revert')  { $revert = 1 }
    elsif ($a eq '--dir')     { $dir = shift @ARGV }
    else { die "unknown argument: $a\n" }
}

my $drv = "$dir/Driver.a";
my $spc = "$dir/space.c";

# The call site: lea -4(%ebp),%eax / push %eax / push %edx / push $1 / push $7
# / push $0x41504d08 / call <rel32> / add $0x14,%esp. The rel32 is whatever the
# link produced, so it is wildcarded.
my $sig_pre  = "\x8d\x45\xfc\x50\x52\x6a\x01\x6a\x07\x68\x08\x4d\x50\x41";
my $sig_post = "\x83\xc4\x14";

# The replacement, same 22 bytes:
#   mov $0x00b2,%dx ; mov $0xf0,%al ; out %al,%dx          enable ACPI
#   mov $0x1004,%dx ; mov $0x2000,%ax ; out %ax,%dx        (SLP_TYPa 0)|SLP_EN
#   nop x5
my $patched = "\x66\xba\xb2\x00" . "\xb0\xf0" . "\xee"
            . "\x66\xba\x04\x10" . "\x66\xb8\x00\x20" . "\x66\xef"
            . "\x90\x90\x90\x90\x90";
die "internal: replacement is not 22 bytes\n" unless length($patched) == 22;

sub slurp {
    my ($f) = @_;
    open my $fh, '<', $f or die "open $f: $!\n";
    binmode $fh;
    local $/;
    my $d = <$fh>;
    close $fh;
    return $d;
}

sub spew {
    my ($f, $d) = @_;
    open my $fh, '>', $f or die "open $f for writing: $!\n";
    binmode $fh;
    print $fh $d;
    close $fh or die "close $f: $!\n";
}

my $sdev = '/etc/conf/sdevice.d';

if ($revert) {
    for my $f ($drv, $spc, "$sdev/pwr", "$sdev/uapm") {
        my $b = "$f.preacpi";
        die "no backup at $b\n" unless -f $b;
        spew($f, slurp($b));
        print "reverted $f from $b\n";
    }
    print "\nNow relink: /etc/conf/cf.d/link_unix -y   then reboot.\n";
    exit 0;
}

# ---- sdevice.d: the two drivers must be configured into the kernel ----
# A stock 5.0.7 ships both disabled. uapm holds the code we patch; pwr defines
# the pm_* symbols uapm references, so enabling uapm alone fails the link.
for my $drvname ('pwr', 'uapm') {
    my $f = "$sdev/$drvname";
    unless (-f $f) {
        die "$f does not exist. This box has no $drvname driver package.\n";
    }
    my $t = slurp($f);
    if ($t =~ /^\Q$drvname\E\s+Y/m) {
        print "$drvname: already enabled\n";
    } elsif ($t =~ s/^(\Q$drvname\E\s+)N/$1Y/m) {
        if (!$dry) {
            spew("$f.preacpi", slurp($f)) unless -f "$f.preacpi";
            spew($f, $t);
        }
        print "$drvname: enabled in sdevice.d\n";
    } else {
        die "$drvname: could not read the enable flag in $f\n";
    }
}

# ---- Driver.a ----
my $d = slurp($drv);
my $n = 0;
my $at = -1;
my $pos = 0;
while ((my $i = index($d, $sig_pre, $pos)) >= 0) {
    # 14 bytes of prefix, 5 bytes of call, 3 bytes of stack fixup
    if (substr($d, $i + 19, 3) eq $sig_post && substr($d, $i + 14, 1) eq "\xe8") {
        $n++;
        $at = $i;
    }
    $pos = $i + 1;
}

if (index($d, $patched) >= 0) {
    print "Driver.a: already patched, leaving it alone\n";
} elsif ($n == 0) {
    die "Driver.a: call signature not found. This build differs from the one\n"
      . "          this patch was written against; do not force it.\n";
} elsif ($n > 1) {
    die "Driver.a: signature found $n times, expected once. Refusing.\n";
} else {
    printf "Driver.a: call site at offset 0x%x\n", $at;
    if (!$dry) {
        spew("$drv.preacpi", $d) unless -f "$drv.preacpi";
        substr($d, $at, 22) = $patched;
        spew($drv, $d);
        print "Driver.a: patched 22 bytes\n";
    }
}

# ---- space.c ----
my $s = slurp($spc);
if ($s =~ /APMPWR_OFF,\s*\/\*\s*0\s+AD_HALT/) {
    print "space.c: already patched, leaving it alone\n";
} elsif ($s =~ s/(\bAPMPWR_READY,)(\s*\/\*\s*0\s+AD_HALT)/APMPWR_OFF,$2/) {
    if (!$dry) {
        spew("$spc.preacpi", slurp($spc)) unless -f "$spc.preacpi";
        spew($spc, $s);
    }
    print "space.c: AD_HALT entry set to APMPWR_OFF\n";
} else {
    die "space.c: could not find the AD_HALT entry of uapm_offstates[].\n";
}

print "\n";
if ($dry) {
    print "Dry run, nothing written.\n";
} else {
    print "Now relink the kernel and reboot:\n";
    print "  /etc/conf/cf.d/link_unix -y\n";
    print "  /etc/shutdown -y -g0 -i6\n";
}
