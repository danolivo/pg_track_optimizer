#!/usr/bin/perl
# An unexpected ERROR while a database's statistics file is being loaded
# must neither hang the backend nor leave the database unusable.
#
# The load runs before the database's table is published.  If an ERROR
# escapes it - for instance from inside a dshash operation that still holds
# one of the table's partition locks - pgto_store_open() must not try to
# clean the table up by scanning it: that scan would wait for the lock this
# very backend holds, forever.  The half-built table is abandoned instead,
# and the next backend opening the database builds and loads a new one.
#
# The failure is simulated with an injection point placed right after
# dshash_find_or_insert() in the loader, i.e. with a partition lock held.
# Skipped when the server was built without --enable-injection-points.

use strict;
use warnings;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->append_conf('postgresql.conf', qq(
shared_preload_libraries = 'pg_track_optimizer'
pg_track_optimizer.mode = 'disabled'
compute_query_id = on
search_path = 'pgto, "\$user", public'
));
$node->start;

my ($probe_ret) = $node->psql('postgres', q{
	CREATE EXTENSION injection_points;
	SELECT injection_points_attach('pgto-probe', 'notice');
	SELECT injection_points_detach('pgto-probe');
});
plan skip_all => 'injection_points extension is not available'
  if $probe_ret != 0;

# Statistics live in their own database, so that arming the injection point
# from 'postgres' does not trip the load it is meant for.
$node->safe_psql('postgres', 'CREATE DATABASE loaddb');
$node->safe_psql('loaddb', 'CREATE EXTENSION pg_track_optimizer');
$node->safe_psql('loaddb', q{
	CREATE TABLE t(x integer);
	SET pg_track_optimizer.mode = 'forced';
	SELECT * FROM t WHERE x < 1;
	SELECT * FROM t WHERE x > 1;
});
my $count_q = 'SELECT count(*), sum(nexecs) FROM pg_track_optimizer';
my $before = $node->safe_psql('loaddb', $count_q);
$node->safe_psql('loaddb', 'SELECT pg_track_optimizer_flush()');
note("before: $before");

$node->restart;

# Arm the point cluster-wide from another database, then touch loaddb: its
# first query loads the file and hits the point.
$node->safe_psql('postgres',
	q{SELECT injection_points_attach('pg_track_optimizer-load-entry', 'error')});

my ($ret, $out, $err) = $node->psql('loaddb', $count_q, timeout => 60);
isnt($ret, 0, 'the query riding on the failed load reports the error');
like($err, qr/pg_track_optimizer-load-entry/,
	'the error comes from the injection point, not from a timeout');

$node->safe_psql('postgres',
	q{SELECT injection_points_detach('pg_track_optimizer-load-entry')});

# The database is not stuck: the next backend builds and loads a new table.
is($node->safe_psql('loaddb', $count_q), $before,
	'the next opener loads the statistics into a new table');

$node->stop;
done_testing();
