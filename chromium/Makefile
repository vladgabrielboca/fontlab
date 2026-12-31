ARCH := $(shell uname -m)
CET_FLAGS := $(if $(filter x86_64,$(ARCH)),-fcf-protection=branch,)
COMMON_CFLAGS := -Os -Wall -Wextra $(CET_FLAGS) -fvisibility=hidden -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-ident -shared -fPIC
COMMON_LDFLAGS := -Wl,--gc-sections -Wl,--as-needed -Wl,-Bsymbolic-functions -Wl,-z,lazy -s
REAL_PANGO ?= $(shell for p in /usr/lib/libpango-1.0.so.0 /usr/lib64/libpango-1.0.so.0 /usr/lib/x86_64-linux-gnu/libpango-1.0.so.0 /usr/lib/aarch64-linux-gnu/libpango-1.0.so.0; do if [ -e "$$p" ]; then echo "$$p"; break; fi; done)

.PHONY: all clean

all: fontlab-text-shim.so $(if $(REAL_PANGO),libpango-1.0.so.0,)

fontlab-text-shim.so: text-shim.c
	$(CC) $(COMMON_CFLAGS) $(COMMON_LDFLAGS) -o $@ $<

libpango-1.0.so.0: text-shim.c
	@test -n "$(REAL_PANGO)" || { echo "error: system libpango-1.0.so.0 not found" >&2; exit 1; }
	$(CC) -shared -x c /dev/null -Wl,-soname,$(REAL_PANGO) -o .pango-stub.so
	$(CC) $(COMMON_CFLAGS) -DFONTLAB_PANGO_PROXY -Wl,-soname,libpango-1.0.so.0 -Wl,--no-as-needed .pango-stub.so $(COMMON_LDFLAGS) -o $@ $<
	rm -f .pango-stub.so

clean:
	rm -f fontlab-text-shim.so libpango-1.0.so.0 .pango-stub.so
