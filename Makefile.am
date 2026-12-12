# -*- Makefile -*-

AM_CPPFLAGS            = ${regular_CPPFLAGS}
AM_CFLAGS              = $(regular_CFLAGS) $(libfuse_CFLAGS) $(libsodium_CFLAGS)

sbin_PROGRAMS          = dynfilefs
dynfilefs_SOURCES      = dynfilefs.c durable.c durable.h storage.c storage.h format.c format.h bitmap.c bitmap.h journal.c journal.h migration.c info.c freeze.c freeze.h report.c report.h crypt.c crypt.h
dynfilefs_LDADD        = $(libfuse_LIBS) $(libsodium_LIBS) -lpthread -lrt -ldl

install-exec-hook:
	ln -sf dynfilefs $(DESTDIR)$(sbindir)/mount.dynfilefs
