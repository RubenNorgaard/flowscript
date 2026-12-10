# FlowScript C VM
#   make          build ./fsrun and ./fsd (the runner daemon)
#   make asan     build ./fsrun-asan (AddressSanitizer + UBSan)
#   make test     API unit test + conformance test against the Python VM
#   make fuzz     run the bytecode fuzzer against ./fsrun-asan
#   make size     size of flowscript.o built with -Os
#   make switches check that every FS_NO_FLOAT / FS_NO_TIME / FS_NO_STR / FS_NO_TEXT combination compiles

CC      ?= cc
CFLAGS  ?= -std=c99 -Wall -Wextra -pedantic -O2 -ffp-contract=off
ASANFLAGS = -std=c99 -Wall -Wextra -pedantic -O1 -g -ffp-contract=off -fno-omit-frame-pointer \
            -fsanitize=address,undefined -fno-sanitize-recover=all
PYTHON  ?= python3

all: fsrun fsd

# the runner daemon (FSD.md): parameters up to the compiler's limit
FSD_FLAGS = -DFS_MAX_PARAMS=64
fsd: fsd.c fs_text.c fs_text.h flowscript.c flowscript.h
	$(CC) $(CFLAGS) $(FSD_FLAGS) -Werror -o $@ fsd.c fs_text.c flowscript.c -lm

# the device runtime on a desktop (fsdev.c with the "sim" board): tests, trying scripts
# the "sim" board: the ESP32 boards' limits (flowscript/boards/esp32_devkit.fsh @limits)
fsdev-sim: fsdev_sim.c fsdev.c fsdev.h fsble.c fsble.h fswifi.c fswifi.h fs_text.c fs_text.h flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -DFS_STR_BYTES=8192 -Werror -o $@ fsdev_sim.c fsdev.c fsble.c fswifi.c fs_text.c flowscript.c -lm

fsd-asan: fsd.c fs_text.c fs_text.h flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) $(FSD_FLAGS) -Werror -o $@ fsd.c fs_text.c flowscript.c -lm

fsrun: fsrun.c flowscript.c flowscript.h
	$(CC) $(CFLAGS) -Werror -o $@ fsrun.c flowscript.c -lm

fsrun-asan: fsrun.c flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -Werror -o $@ fsrun.c flowscript.c -lm

asan: fsrun-asan

# Reduced builds (feature switches), sanitized: the conformance test runs every
# program on each one whose switches it allows, and checks the others refuse it.
fsrun-nofloat: fsrun.c flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -DFS_NO_FLOAT -Werror -o $@ fsrun.c flowscript.c

fsrun-notime-nostr: fsrun.c flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -DFS_NO_TIME -DFS_NO_STR -Werror -o $@ fsrun.c flowscript.c -lm

fsrun-notext: fsrun.c flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -DFS_NO_TEXT -Werror -o $@ fsrun.c flowscript.c -lm

fsrun-min: fsrun.c flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -DFS_NO_FLOAT -DFS_NO_TIME -DFS_NO_STR -DFS_NO_TEXT -Werror -o $@ fsrun.c flowscript.c

# A small string memory: the collector runs often (conformance: against flowscript run --str-bytes)
fsrun-tinystr: fsrun.c flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -DFS_STR_BYTES=256 -Werror -o $@ fsrun.c flowscript.c -lm

VARIANTS = fsrun-nofloat fsrun-notime-nostr fsrun-notext fsrun-min fsrun-tinystr

# every combination of the switches must compile without warnings
switches:
	@for a in "" -DFS_NO_FLOAT; do for b in "" -DFS_NO_TIME; do for c in "" -DFS_NO_STR; do \
	 for d in "" -DFS_NO_TEXT; do for e in "" -DFS_NO_RECORD; do f="$$a $$b $$c $$d $$e"; \
	  $(CC) -std=c99 -Wall -Wextra -pedantic -Werror -O2 -ffp-contract=off $$f -c -o /dev/null flowscript.c || exit 1; \
	  $(CC) -std=c99 -Wall -Wextra -pedantic -Werror -O2 -ffp-contract=off $$f -c -o /dev/null fsrun.c || exit 1; \
	done; done; done; done; done; \
	$(CC) -std=c2x -Wall -Wextra -pedantic -Werror -O2 -ffp-contract=off -c -o /dev/null flowscript.c && \
	echo "switches: all 32 combinations compile (C99), and the VM compiles as C23"

flowscript.o: flowscript.c flowscript.h
	$(CC) -std=c99 -Wall -Wextra -pedantic -Werror -Os -ffp-contract=off -c -o $@ flowscript.c

size: flowscript.o
	size flowscript.o

test_api: test_api.c flowscript.c flowscript.h
	$(CC) $(ASANFLAGS) -Werror -o $@ test_api.c flowscript.c -lm

test: fsrun fsrun-asan test_api switches $(VARIANTS)
	cd .. && $(PYTHON) -m flowscript compile tests/api/api.fs -o c/test_api.fsb > /dev/null
	cd .. && $(PYTHON) -m flowscript compile tests/api/params.fs -o c/test_params.fsb > /dev/null
	./test_api test_api.fsb test_params.fsb
	cd .. && $(PYTHON) tests/conformance.py

fuzz: fsrun-asan
	cd .. && $(PYTHON) tests/fuzz_c.py

clean:
	rm -f fsrun fsrun-asan test_api test_api.fsb test_params.fsb flowscript.o $(VARIANTS)
	rm -rf *.dSYM

.PHONY: all asan size test fuzz clean switches
