# Makefile.am, was previously Makefile.in (before 2021)
AM_CPPFLAGS = -I$(srcdir)/jpeg-6b-steg

# The JPEG library, modified to hand the DCT coefficients to steg_use_bit()
noinst_LIBRARIES = jpeg-6b-steg/libjpeg.a

jpeg_6b_steg_libjpeg_a_SOURCES = \
	jpeg-6b-steg/jcapimin.c jpeg-6b-steg/jcapistd.c jpeg-6b-steg/jcparam.c \
	jpeg-6b-steg/jdatadst.c jpeg-6b-steg/jcinit.c jpeg-6b-steg/jcmaster.c \
	jpeg-6b-steg/jcmarker.c jpeg-6b-steg/jcmainct.c \
	jpeg-6b-steg/jcprepct.c jpeg-6b-steg/jccoefct.c jpeg-6b-steg/jccolor.c \
	jpeg-6b-steg/jcsample.c jpeg-6b-steg/jchuff.c jpeg-6b-steg/jcdctmgr.c \
	jpeg-6b-steg/jfdctint.c jpeg-6b-steg/jdapimin.c \
	jpeg-6b-steg/jdapistd.c jpeg-6b-steg/jdmaster.c jpeg-6b-steg/jdinput.c \
	jpeg-6b-steg/jdmarker.c jpeg-6b-steg/jdhuff.c jpeg-6b-steg/jdphuff.c \
	jpeg-6b-steg/jdmainct.c jpeg-6b-steg/jdcoefct.c \
	jpeg-6b-steg/jdpostct.c jpeg-6b-steg/jddctmgr.c \
	jpeg-6b-steg/jidctint.c jpeg-6b-steg/jdsample.c jpeg-6b-steg/jdcolor.c \
	jpeg-6b-steg/jcomapi.c jpeg-6b-steg/jutils.c jpeg-6b-steg/jerror.c \
	jpeg-6b-steg/jmemmgr.c jpeg-6b-steg/jmemnobs.c jpeg-6b-steg/jchuff.h \
	jpeg-6b-steg/jdct.h jpeg-6b-steg/jdhuff.h jpeg-6b-steg/jerror.h \
	jpeg-6b-steg/jinclude.h jpeg-6b-steg/jmemsys.h jpeg-6b-steg/jmorecfg.h \
	jpeg-6b-steg/jpegint.h jpeg-6b-steg/jpeglib.h jpeg-6b-steg/jversion.h

EXTRA_DIST = jpeg-6b-steg/README

bin_PROGRAMS = outguess outguess-histogram

outguess_SOURCES = outguess.c outguess.h \
                   ui.c ui.h \
                   arc.c arc.h \
                   golay.c golay.h \
                   iterator.c iterator.h \
                   md5.c md5.h \
                   deflate.c deflate.h \
                   image.c \
                   format.c \
                   jpg.c \
                   png.c \
                   webp.c

outguess_LDADD = jpeg-6b-steg/libjpeg.a

outguess_histogram_SOURCES = histogram.c outguess.h

# Install seek_script
dist_bin_SCRIPTS = seek_script

# Called by this name, outguess writes the raw bits for outguess-histogram
install-exec-hook:
	cd $(DESTDIR)$(bindir) && rm -f outguess-extract$(EXEEXT) && \
	    $(LN_S) outguess$(EXEEXT) outguess-extract$(EXEEXT)

uninstall-hook:
	rm -f $(DESTDIR)$(bindir)/outguess-extract$(EXEEXT)
