# contrib/pg_track_optimizer/Makefile

MODULE_big = pg_track_optimizer
OBJS = \
	$(WIN32RES) \
	pg_track_optimizer.o plan_error.o queryid_mask.o rstats.o
PGFILEDESC = "pg_track_optimizer - track planning decisions"

EXTENSION = pg_track_optimizer
EXTVERSION = 0.9.3

DATA = pg_track_optimizer--$(EXTVERSION).sql

REGRESS = interface join_filtering pg_track_optimizer rstats subplan privileges effort reread rescan weighted_means early_termination \
	queryid_mask dropdb_cleanup

TAP_TESTS = 1

EXTRA_CLEAN = $(EXTENSION)-$(EXTVERSION).zip

# Outside a PostgreSQL source tree, build against the installed server.  The
# PGXN client runs a plain "make PG_CONFIG=...", without USE_PGXS.
ifndef USE_PGXS
ifeq ($(wildcard ../../src/Makefile.global),)
USE_PGXS = 1
endif
endif

# The tests refer to the extension's objects without the pgto schema.  Give
# each test session that search_path, so that "make installcheck" and
# "pgxn check" work against any server, not only one configured for it.
installcheck check: export PGOPTIONS := $(PGOPTIONS) -c search_path=pgto,public

ifdef USE_PGXS
EXTRA_REGRESS_OPTS=--temp-config=$(CURDIR)/pg_track_optimizer.conf
PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = contrib/pg_track_optimizer
top_builddir = ../..
EXTRA_REGRESS_OPTS=--temp-config=$(top_srcdir)/$(subdir)/pg_track_optimizer.conf
# 004_torn_entry_injection.pl needs the injection_points extension, which the
# top-level "install" target does not cover.
EXTRA_INSTALL = src/test/modules/injection_points
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif

# Distribution target for PGXN
dist:
	git archive --format zip --prefix=$(EXTENSION)-$(EXTVERSION)/ \
		--output $(EXTENSION)-$(EXTVERSION).zip HEAD

.PHONY: dist
