#!/bin/sh

# autogen.sh with clean option

# Use clean option
if [ "$1" = "clean" -a ! -e Makefile ]
then
    echo "Vanishing the code"
    rm -rf aclocal.m4 ar-lib autom4te.cache compile confdefs.h config.* configure \
           depcomp install-sh Makefile.in missing src/Makefile.in test-driver \
           tests/Makefile.in
    exit 0
fi

# Do not use clean option
if [ "$1" = "clean" -a -e Makefile ]
then
    echo "I can not clean. Use '$ make distclean'."
    exit 0
fi

# Do autoreconf
autoreconf -i \
   && { echo " "; \
        echo "Done. You can use the 'clean' option to vanish the source code."; \
        echo "Example of use: $ ./autogen clean"; \
      } \
   || { echo "We have a problem..."; exit 1; }
