CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c11
SDL_CFLAGS := $(shell pkg-config --cflags sdl2 sqlite3 2>/dev/null)
SDL_LIBS := $(shell pkg-config --libs sdl2 sqlite3 2>/dev/null || echo "-lSDL2 -lsqlite3")
LDLIBS := $(SDL_LIBS) -lm

divan: src/main.c vendor/stb_image.h
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -o $@ src/main.c $(LDLIBS)

install: divan
	install -Dm755 divan $(HOME)/.local/bin/divan
	install -Dm644 divan.desktop $(HOME)/.local/share/applications/divan.desktop

test: divan
	python3 tests/make_fixture.py /tmp/divan-fixture
	./divan --dump --lutris-data /tmp/divan-fixture/data \
		--lutris-config /tmp/divan-fixture/config \
		--retroarch-dir /tmp/divan-fixture/retroarch \
		--radio /tmp/divan-fixture/radio.m3u
	SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy ./divan --smoke \
		--lutris-data /tmp/divan-fixture/data \
		--lutris-config /tmp/divan-fixture/config \
		--retroarch-dir /tmp/divan-fixture/retroarch \
		--radio /tmp/divan-fixture/radio.m3u --category Radio
	@echo "smoke OK"

clean:
	rm -f divan

.PHONY: install test clean
