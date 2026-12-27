AC_PREREQ([2.69])
AC_INIT([outguess],[0.4],[https://github.com/soluvyn/outguess/issues])
AC_CONFIG_SRCDIR([src/outguess.c])
AC_CONFIG_HEADERS([config.h])
AM_INIT_AUTOMAKE([foreign subdir-objects])

# Checks for programs.
AC_PROG_CC
AC_USE_SYSTEM_EXTENSIONS
AM_PROG_AR
AC_PROG_RANLIB
AC_PROG_LN_S

# Checks for libraries.
AC_SEARCH_LIBS([sqrt], [m])
AC_CHECK_FUNC([getopt_long], [],
  [AC_MSG_ERROR([getopt_long is needed for the command line options])])

AC_CONFIG_FILES([Makefile src/Makefile tests/Makefile])
AC_OUTPUT
