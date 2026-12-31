# SPDX-License-Identifier: GPL-3.0-or-later
CFLAGS ?= -O2 -g
CFLAGS += -std=c11 -Wall -Wextra
SANITIZE = -fsanitize=address,undefined -fno-sanitize-recover=all

SRC = src/imsc.c src/session.c src/slot.c
HDR = src/imsc.h src/session.h src/slot.h

WLAN = src/imsa.c src/woa.c
WLAN_HDR = src/imsa.h src/woa.h

all: build/lisbon-ims build/lisbon-wlan

build/%.o: src/%.c $(HDR) $(WLAN_HDR)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c -o $@ $<

build/lisbon-ims: build/main.o $(SRC:src/%.c=build/%.o)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

build/lisbon-wlan: build/wlan.o $(WLAN:src/%.c=build/%.o)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

build/test-ims: tests/test-ims.c $(SRC) $(HDR)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SANITIZE) -Isrc -o $@ tests/test-ims.c $(SRC) $(LDFLAGS)

build/test-wlan: tests/test-wlan.c $(WLAN) $(WLAN_HDR)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SANITIZE) -Isrc -o $@ tests/test-wlan.c $(WLAN) $(LDFLAGS)

check: build/test-ims build/test-wlan
	./build/test-ims
	./build/test-wlan

build/shim.so: tests/service/shim.c
	@mkdir -p build
	$(CC) -shared -fPIC -O1 -Wall -Wextra -o $@ $< -ldl

# the program itself against a simulated modem and imsd, about 100 s; needs python3 and nothing else
check-service: build/lisbon-ims build/shim.so
	python3 -B tests/service/service.py build/lisbon-ims build/shim.so $(CASES)

# lisbon-wlan against a simulated modem, tunnel service and far end, about 10 s
check-wlan: build/lisbon-wlan build/shim.so
	python3 -B tests/service/wlan.py build/lisbon-wlan build/shim.so $(CASES)

build/san/lisbon-wlan: src/wlan.c $(WLAN) $(WLAN_HDR)
	@mkdir -p build/san
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SANITIZE) -o $@ src/wlan.c $(WLAN) $(LDFLAGS)

check-wlan-san: build/san/lisbon-wlan build/shim.so
	ASAN_OPTIONS=verify_asan_link_order=0:detect_leaks=0 python3 -B tests/service/wlan.py build/san/lisbon-wlan build/shim.so $(CASES)

# the same with the sanitizers
build/san/lisbon-ims: src/main.c $(SRC) $(HDR)
	@mkdir -p build/san
	$(CC) $(CPPFLAGS) $(CFLAGS) $(SANITIZE) -o $@ src/main.c $(SRC) $(LDFLAGS)

check-service-san: build/san/lisbon-ims build/shim.so
	ASAN_OPTIONS=verify_asan_link_order=0:detect_leaks=0 python3 -B tests/service/service.py build/san/lisbon-ims build/shim.so $(CASES)

install: all
	install -Dm755 build/lisbon-ims $(DESTDIR)/usr/libexec/lisbon-ims
	install -Dm644 packaging/lisbon-ims.service $(DESTDIR)/usr/lib/systemd/system/lisbon-ims.service
	install -Dm644 packaging/lisbon-ims.sysusers $(DESTDIR)/usr/lib/sysusers.d/lisbon-ims.conf
	install -Dm644 packaging/lisbon-ims.tmpfiles $(DESTDIR)/usr/lib/tmpfiles.d/lisbon-ims.conf
	install -Dm644 packaging/lisbon-ims.rules $(DESTDIR)/usr/lib/udev/rules.d/60-lisbon-ims.rules
	install -Dm755 build/lisbon-wlan $(DESTDIR)/usr/libexec/lisbon-wlan
	install -Dm644 packaging/lisbon-wlan.service $(DESTDIR)/usr/lib/systemd/system/lisbon-wlan.service
	install -Dm644 packaging/lisbon-wlan.sysusers $(DESTDIR)/usr/lib/sysusers.d/lisbon-wlan.conf
	install -Dm644 packaging/lisbon-wlan.rules $(DESTDIR)/usr/lib/udev/rules.d/60-lisbon-wlan.rules

clean:
	rm -rf build

.PHONY: all check check-service check-service-san check-wlan check-wlan-san install clean
