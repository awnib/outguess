TESTS = embed_extract.sh \
        two_messages.sh \
        errors.sh \
        test_seek.sh \
        formats.sh \
        cli.sh \
        damaged.sh

# images/make.py documents how the images were made
EXTRA_DIST = $(TESTS) message.txt test.jpg test.png images

CLEANFILES = og-* outguess-extract

clean-local:
	rm -rf seek.tmp
