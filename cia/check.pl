#!/usr/bin/env perl
# Checks a finished CIA: title ID, and that the banner and icon inside are the ones given. A wrong title ID would install as
# another app; a damaged banner can crash the HOME menu.   check.pl <cia> <banner.bnr> <icon.smdh> <title id>
use strict; use warnings;
my ($cia, $bnr, $smdh, $want) = @ARGV;
sub slurp { open my $f, '<:raw', $_[0] or die "$_[0]: $!\n"; local $/; <$f> }
my $d = slurp($cia);
my $n = index($d, 'NCCH') - 0x100; die "no NCCH in $cia\n" if $n < 0;
my ($lo, $hi) = unpack 'V2', substr($d, $n + 0x118, 8);
my $id = sprintf '%08X%08X', $hi, $lo;
die "title ID is $id, not $want\n" if $id ne $want;
my $e = $n + 0x200 * unpack('V', substr($d, $n + 0x1A0, 4));
my %f;
for my $i (0 .. 9) { my ($name, $off, $len) = unpack 'Z8V2', substr($d, $e + 16 * $i, 16); $f{$name} = substr($d, $e + 0x200 + $off, $len) if length $name }
for (['banner', $bnr], ['icon', $smdh]) { my ($name, $file) = @$_; die "the $name in $cia is not $file\n" if ($f{$name} // '') ne slurp($file) }
print "$cia: title ID $id, banner and icon OK\n";
