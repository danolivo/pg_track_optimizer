#!/usr/bin/perl
# Per-database, per-version statistics files.
#
# Every database keeps its statistics in its own file, named after the data
# layout version and the database OID, and loaded lazily - when the database
# is first touched after a restart, not for the whole cluster at once.
# Files of any other layout version (including the single file of the
# versions that kept every database together) are removed at startup, and
# DROP DATABASE removes the dropped database's file.

use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->append_conf('postgresql.conf', qq(
shared_preload_libraries = 'pg_track_optimizer'
pg_track_optimizer.mode = 'forced'
compute_query_id = on
search_path = 'pgto, "\$user", public'
));
$node->start;

my $statdir = $node->data_dir . '/pg_stat_tmp';

foreach my $db ('db1', 'db2')
{
	$node->safe_psql('postgres', "CREATE DATABASE $db");
	$node->safe_psql($db, 'CREATE EXTENSION pg_track_optimizer');
	$node->safe_psql($db, 'CREATE TABLE t(x integer)');
}

# Different number of distinct queries in each database, so that a mix-up
# between the two would show.
$node->safe_psql('db1', 'SELECT * FROM t WHERE x < 1');
$node->safe_psql('db1', 'SELECT * FROM t WHERE x > 1');
$node->safe_psql('db2', 'SELECT count(*) FROM t');

my $fmtver = $node->safe_psql('db1',
	'SELECT format_version FROM pg_track_optimizer_status');
cmp_ok($fmtver, '>', 0, 'status reports the data layout version');

my %oid;
foreach my $db ('db1', 'db2')
{
	$oid{$db} = $node->safe_psql('postgres',
		"SELECT oid FROM pg_database WHERE datname = '$db'");
}
sub stat_file
{
	my ($db) = @_;
	return "$statdir/pg_track_optimizer.$fmtver.$oid{$db}.stat";
}

# Freeze the tables before taking the reference counts.
$node->safe_psql('postgres',
	q{ALTER SYSTEM SET pg_track_optimizer.mode = 'disabled'});
$node->safe_psql('postgres', 'SELECT pg_reload_conf()');

my $count_q = 'SELECT count(*), sum(nexecs) FROM pg_track_optimizer';
my %before = map { $_ => $node->safe_psql($_, $count_q) } ('db1', 'db2');
note("before: db1=$before{db1} db2=$before{db2}");
isnt($before{db1}, $before{db2}, 'the two databases hold different statistics');

# One explicit flush writes every database, each into its own file.
$node->safe_psql('db1', 'SELECT pg_track_optimizer_flush()');
ok(-s stat_file('db1'), 'db1 has its own non-empty statistics file');
ok(-s stat_file('db2'), 'db2 has its own non-empty statistics file');
ok(!-e "$statdir/pg_track_optimizer.stat", 'no cluster-wide file is written');

# Plant files that must not survive the next start: the legacy single file,
# a file of another layout version and a leftover temporary file of the
# current one.  A file of somebody else must stay.
$node->stop;
my @stale = (
	"$statdir/pg_track_optimizer.stat",
	"$statdir/pg_track_optimizer.20000101.$oid{db1}.stat",
	"$statdir/pg_track_optimizer.$fmtver.$oid{db1}.tmp",
);
my $foreign = "$statdir/not_pg_track_optimizer.stat";
foreach my $f (@stale, $foreign)
{
	open(my $fh, '>', $f) or die "cannot create $f: $!";
	print $fh "junk";
	close($fh);
}

my $logstart = -s $node->logfile // 0;
$node->start;

# Touch db1 only: its file is loaded, db2's is not yet.
is($node->safe_psql('db1', $count_q), $before{db1},
	'db1 statistics are loaded back after restart');
ok($node->log_contains(
		qr/records loaded from file "[^"]*\.$oid{db1}\.stat"/, $logstart),
	'db1 file has been loaded');
ok(!$node->log_contains(
		qr/records loaded from file "[^"]*\.$oid{db2}\.stat"/, $logstart),
	'db2 file is not loaded before db2 is touched');

foreach my $f (@stale)
{
	ok(!-e $f, "stale file removed at startup: $f");
}
ok(-e $foreign, 'a file that does not belong to the extension is kept');
ok(-e stat_file('db1') && -e stat_file('db2'),
	'statistics files of the current version are kept');

# Now db2.
is($node->safe_psql('db2', $count_q), $before{db2},
	'db2 statistics are loaded back independently');

# DROP DATABASE removes the dropped database's file, and a later flush does
# not bring it back.
$node->safe_psql('postgres', 'DROP DATABASE db2');
ok(!-e stat_file('db2'), 'DROP DATABASE removes the statistics file');
$node->safe_psql('db1', 'SELECT pg_track_optimizer_flush()');
ok(!-e stat_file('db2'), 'a later flush does not write the dropped database');
ok(-e stat_file('db1'), 'the other database keeps its file');

$node->stop;
done_testing();
