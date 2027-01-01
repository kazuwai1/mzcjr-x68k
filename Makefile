# libmzcjr - Mzcjr kana-kanji conversion library for Human68k / X68000
# (MoFEP/M engine). Freestanding core: no stdio, caller provides
# work buffer and file I/O callbacks (see include/mzcjr.h).
#
#   make            -> libmzcjr.a
#   make test       -> host (ASan) + run68 comparison tests
#   make clean
#
# ELF2X68K: empty (default) = elf2x68k tools on PATH.
# Set ELF2X68K=<dir> to use <dir>/bin/m68k-xelf-*.
# RUN68: run68 command (default: run68 on PATH).
# REAL_DIC: real dictionary for the test (default: skipped when
# ../mozc/m68k_sys.dic is absent; set REAL_DIC=<path> to use one).

ifeq ($(ELF2X68K),)
CC      := m68k-xelf-gcc
AR      := m68k-xelf-ar
SIZE    := m68k-xelf-size
else
CC      := $(ELF2X68K)/bin/m68k-xelf-gcc
AR      := $(ELF2X68K)/bin/m68k-xelf-ar
SIZE    := $(ELF2X68K)/bin/m68k-xelf-size
endif
RUN68   ?= run68

CFLAGS  := -m68000 -Os -g0 -Wall -Wextra -fno-common \
           -ffreestanding -fno-asynchronous-unwind-tables \
           -fno-exceptions -Iinclude

HOSTCC  ?= gcc
HOSTCFLAGS := -O2 -g -Wall -Wextra -Iinclude \
              -fsanitize=address,undefined

REAL_DIC ?= $(wildcard ../mozc/m68k_sys.dic)
ifeq ($(REAL_DIC),)
REAL_DIC := -
endif

all: libmzcjr.a

libmzcjr.a: src/mzcjr.o src/mzcjr_anthy.o
	$(AR) rcs $@ src/mzcjr.o src/mzcjr_anthy.o
	$(SIZE) $@

src/mzcjr.o: src/mzcjr.c include/mzcjr.h
	$(CC) $(CFLAGS) -c $< -o $@

src/mzcjr_anthy.o: src/mzcjr_anthy.c include/mzcjr.h include/anthy/anthy.h
	$(CC) $(CFLAGS) -c $< -o $@

tests/test_host: tests/test_mzcjr.c src/mzcjr.c src/mzcjr_anthy.c \
		include/mzcjr.h include/anthy/anthy.h
	$(HOSTCC) $(HOSTCFLAGS) -o $@ tests/test_mzcjr.c \
		src/mzcjr.c src/mzcjr_anthy.c

tests/test_mzcjr.x: tests/test_mzcjr.c libmzcjr.a include/mzcjr.h \
		include/anthy/anthy.h
	$(CC) -m68000 -Os -g0 -Iinclude -o $@ tests/test_mzcjr.c \
		libmzcjr.a -lgcc

test: tests/test_host tests/test_mzcjr.x
	@echo "== host test (ASan) =="
	rm -f tests/MLEARN.DAT MUSERDIC.TXT
	./tests/test_host tests/sample.dic $(REAL_DIC) tests/MLEARN.DAT \
		> tests/host_output.txt; rc=$$?; \
		cat tests/host_output.txt; test $$rc -eq 0
	@echo "== run68 test =="
	cp tests/sample.dic tests/SAMPLE.DIC
	rm -f tests/MLEARN.DAT tests/MUSERDIC.TXT
	if [ "$(REAL_DIC)" != "-" ]; then \
		cp $(REAL_DIC) tests/MZCJR.DIC; \
		cd tests && $(RUN68) test_mzcjr.x SAMPLE.DIC MZCJR.DIC \
			MLEARN.DAT > run68_output.txt; \
	else \
		cd tests && $(RUN68) test_mzcjr.x SAMPLE.DIC - \
			MLEARN.DAT > run68_output.txt; \
	fi; rc=$$?; cat $(CURDIR)/tests/run68_output.txt; test $$rc -eq 0
	python3 tests/check_output.py tests/host_output.txt \
		tests/run68_output.txt

clean:
	rm -f src/mzcjr.o src/mzcjr_anthy.o libmzcjr.a \
		tests/test_host tests/test_mzcjr.x tests/test_mzcjr.x.elf \
		tests/host_output.txt tests/run68_output.txt \
		tests/SAMPLE.DIC tests/MZCJR.DIC tests/MLEARN.DAT \
		MUSERDIC.TXT tests/MUSERDIC.TXT \
		MLEARNH.DAT tests/MLEARNH.DAT \
		MUSER2.TXT tests/MUSER2.TXT MLEARNB.DAT tests/MLEARNB.DAT

.PHONY: all test clean
