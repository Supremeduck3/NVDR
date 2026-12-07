# NVDR — still images (format v10) and sequences.
#
# Deliberately dependency-free: C11, libm, zlib and stb_image
# (third_party/). Nothing
# here needs a GPU, and nothing here should start needing one.

CC      = gcc
# The sources by part: shared, still pictures, sequences, albums.
INC     = -Isrc/common -Isrc/image -Isrc/video -Isrc/album -Ithird_party
# OpenMP parallelises the sequence encoder's block motion search, which is
# per-block and shares nothing. Without it the pragmas are ignored and the
# build still works. Asked once (:=), by whether -fopenmp defines _OPENMP
# on a header of ours: no /dev/null and no stdin, so it works from cmd.exe
# as well.
OPENMP := $(if $(findstring _OPENMP,$(shell $(CC) -fopenmp -dM -E $(INC) src/common/entropy.h 2>&1)),-fopenmp)
CFLAGS  = -std=c11 -O3 -Wall -Wextra -Wno-unused-parameter $(INC) $(OPENMP)
LDLIBS  = -lm -lz

CODEC   = src/image/nvdr.c src/common/entropy.c src/common/grain.c src/common/restore.c src/common/extras.c
# nvdr.c is one translation unit in parts (src/image/nvdr_*.inc), which it includes.
HEADERS = src/image/nvdr.h src/common/entropy.h src/common/grain.h src/common/restore.h src/image/priors.h src/common/extras.h $(wildcard src/image/nvdr_*.inc)
SEQ     = $(CODEC) src/video/nvdrv.c src/video/mc.c
SEQ_H   = $(HEADERS) src/video/nvdrv.h src/video/mc.h src/video/seqpriors.h
# Everything built goes to build/: the tools, the fuzzer, the library and
# its objects, and the research programs the targets below need.
TOOLS   = $(addprefix build/,nvdr_encode nvdr_decode nvdrv_encode nvdrv_decode nvdr_album nvdr_png nvdr_batch)

all: $(TOOLS)

# The folder the tools go to, made once. Plain `mkdir build`, not
# `mkdir -p`: a Windows make without a Unix shell runs recipes in cmd.exe,
# where -p is a folder name and the second rule to run it fails.
build:
	mkdir build

build/nvdr_encode: tools/nvdr_encode.c $(CODEC) $(HEADERS) | build
	$(CC) $(CFLAGS) -o $@ tools/nvdr_encode.c $(CODEC) $(LDLIBS)

build/nvdr_decode: tools/nvdr_decode.c $(CODEC) $(HEADERS) | build
	$(CC) $(CFLAGS) -o $@ tools/nvdr_decode.c $(CODEC) $(LDLIBS)

build/nvdr_album: tools/nvdr_album.c src/album/nvda.c src/album/nvda.h $(SEQ) $(SEQ_H) | build
	$(CC) $(CFLAGS) -o $@ tools/nvdr_album.c src/album/nvda.c $(SEQ) $(LDLIBS)

build/nvdr_batch: tools/nvdr_batch.c src/common/pngwrap.c src/common/pngwrap.h $(CODEC) $(HEADERS) | build
	$(CC) $(CFLAGS) -o $@ tools/nvdr_batch.c src/common/pngwrap.c $(CODEC) $(LDLIBS)

build/nvdr_png: tools/nvdr_png.c src/common/pngwrap.c src/common/pngwrap.h src/album/nvda.c src/album/nvda.h $(SEQ) $(SEQ_H) | build
	$(CC) $(CFLAGS) -o $@ tools/nvdr_png.c src/common/pngwrap.c src/album/nvda.c $(SEQ) $(LDLIBS)

build/nvdrv_encode: tools/nvdrv_encode.c $(SEQ) $(SEQ_H) | build
	$(CC) $(CFLAGS) -o $@ tools/nvdrv_encode.c $(SEQ) $(LDLIBS)

build/nvdrv_decode: tools/nvdrv_decode.c $(SEQ) $(SEQ_H) | build
	$(CC) $(CFLAGS) -o $@ tools/nvdrv_decode.c $(SEQ) $(LDLIBS)

# The codec as a library, for a program that calls it instead of running
# the tools: libnvdr.a, and with `make install` the headers, the tools and
# a pkg-config file under PREFIX. Link with what `pkg-config --libs
# --static nvdr` says: -lnvdr -lm -lz, and OpenMP when built with it.
# LIB_VERSION is the still container's version and the sequence format's.
LIB_VERSION = 18.21
LIB_SRC = $(SEQ) src/album/nvda.c src/common/pngwrap.c
LIB_OBJ = $(LIB_SRC:src/%.c=build/obj/%.o)
LIB_H   = src/image/nvdr.h src/video/nvdrv.h src/album/nvda.h src/common/pngwrap.h src/common/extras.h

build/obj/%.o: src/%.c $(SEQ_H) src/album/nvda.h src/common/pngwrap.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -c -o $@ $<

build/libnvdr.a: $(LIB_OBJ)
	$(AR) rcs $@ $^

PREFIX ?= /usr/local
install: all build/libnvdr.a
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib/pkgconfig $(DESTDIR)$(PREFIX)/include/nvdr
	install -m 755 $(TOOLS) $(DESTDIR)$(PREFIX)/bin
	install -m 644 build/libnvdr.a $(DESTDIR)$(PREFIX)/lib
	install -m 644 $(LIB_H) $(DESTDIR)$(PREFIX)/include/nvdr
	printf 'prefix=%s\nlibdir=$${prefix}/lib\nincludedir=$${prefix}/include/nvdr\n\nName: nvdr\nDescription: NVDR still image and sequence codec\nVersion: %s\nLibs: -L$${libdir} -lnvdr\nLibs.private: -lm -lz %s\nCflags: -I$${includedir}\n' \
	    '$(PREFIX)' '$(LIB_VERSION)' '$(OPENMP)' > $(DESTDIR)$(PREFIX)/lib/pkgconfig/nvdr.pc

# The regression gate: encodes every sample, checks quality against a
# floor, checks the encoder is deterministic, and checks the C and JS
# decoders agree byte for byte.
check: $(TOOLS)
	python3 tests/verify.py

# Mutates real containers and decodes them under AddressSanitizer and
# UndefinedBehaviorSanitizer. Any out-of-bounds access stops it with the
# offending input left in fuzz_last_input.bin.
build/fuzz_nvdr: tests/fuzz.c src/album/nvda.c src/album/nvda.h $(SEQ) $(SEQ_H)
	@mkdir -p build
	$(CC) -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
	    $(INC) $(OPENMP) -o $@ tests/fuzz.c src/album/nvda.c $(SEQ) $(LDLIBS)

fuzz: build/fuzz_nvdr

# The models a sequence starts from, from the encoder's NVDRV_DUMP runs
# (it includes nvdr.c itself, for the models' layout).
build/seqpriors: research/seqpriors.c $(CODEC) $(HEADERS)
	mkdir -p build
	$(CC) $(CFLAGS) $(INC) -o $@ research/seqpriors.c src/common/entropy.c src/common/grain.c src/common/restore.c src/common/extras.c $(LDLIBS)

build/convert: research/convert.c $(CODEC) $(HEADERS)
	mkdir -p build
	$(CC) $(CFLAGS) -o $@ research/convert.c $(CODEC) $(LDLIBS)

# NVDR against the browser's JPEG and WebP, and AVIF, JPEG XL and HEIC
# when avifenc, cjxl and heif-enc are installed, at equal quality (see
# bench/bench_codecs.mjs); writes data/output/bench/.
bench: build/nvdr_encode build/nvdr_decode build/convert
	node bench/bench_codecs.mjs

# The same on five large camera photos (2.5 to 21 MP), fetched and
# developed from raw by bench/fetch_photos.py (needs rawpy).
bench-photos: build/nvdr_encode build/nvdr_decode build/convert
	python3 bench/fetch_photos.py
	node bench/bench_codecs.mjs data/photos/*.png

# The decoder for the browser, as WebAssembly: clang and wasm-ld only.
wasm: web/public/nvdr.wasm

web/public/nvdr.wasm: $(CODEC) $(HEADERS) src/video/mc.c src/video/mc.h web/wasm/api.c web/wasm/libc.c web/wasm/include/*.h web/wasm/build.sh
	./web/wasm/build.sh

# The example files web/public/galeria.html shows: one image, and an album
# whose photos are a pan over one test picture, interleaved with others.
demo: build/nvdr_encode build/nvdr_album
	mkdir -p web/public/demo data/output/demo_frames
	$(CC) -std=c11 -O2 $(INC) -o build/frames research/frames.c $(CODEC) $(LDLIBS)
	build/frames tests/images/iss_station_1920.jpg data/output/demo_frames pan 6
	build/nvdr_encode tests/images/iss_station_1920.jpg web/public/demo/estacao.nvdr > /dev/null
	build/nvdr_album pack web/public/demo/galeria.nvda data/output/demo_frames/f000.ppm tests/images/iss_aurora.jpg \
	    data/output/demo_frames/f001.ppm data/output/demo_frames/f002.ppm tests/images/iss_soyuz.jpg \
	    data/output/demo_frames/f003.ppm data/output/demo_frames/f004.ppm data/output/demo_frames/f005.ppm

clean:
	rm -rf build

.PHONY: all check clean fuzz demo bench bench-photos install
