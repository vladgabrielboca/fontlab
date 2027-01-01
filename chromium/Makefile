ARCH := $(shell uname -m)
CET_FLAGS := $(if $(filter x86_64,$(ARCH)),-fcf-protection=branch,)
COMMON_CFLAGS := -Os -Wall -Wextra $(CET_FLAGS) -fvisibility=hidden -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-ident -shared -fPIC
COMMON_LDFLAGS := -Wl,--gc-sections -Wl,--as-needed -Wl,-Bsymbolic-functions -Wl,-z,lazy -s
COMMON_LIBS := -ldl -pthread

ifeq ($(ARCH),x86_64)
  WANT_MACH := 3e 00
  PANGO_DIRS := /usr/lib64 /usr/lib/x86_64-linux-gnu /usr/lib
else ifeq ($(ARCH),aarch64)
  WANT_MACH := b7 00
  PANGO_DIRS := /usr/lib64 /usr/lib/aarch64-linux-gnu /usr/lib
else ifeq ($(ARCH),riscv64)
  WANT_MACH := f3 00
  PANGO_DIRS := /usr/lib64 /usr/lib/riscv64-linux-gnu /usr/lib
else
  WANT_MACH :=
  PANGO_DIRS := /usr/lib64 /usr/lib
endif

REAL_PANGO ?= ${shell \
	pc_dir=$$(pkg-config --variable=libdir pango 2>/dev/null || true); \
	cands=""; \
	if [ -n "$$pc_dir" ]; then cands="$$pc_dir/libpango-1.0.so.0"; fi; \
	for d in $(PANGO_DIRS); do cands="$$cands $$d/libpango-1.0.so.0"; done; \
	for p in $$cands; do \
		[ -r "$$p" ] || continue; \
		rp=$$(realpath "$$p" 2>/dev/null || echo "$$p"); \
		case "$$rp" in */fontlab/*) continue ;; esac; \
		hdr=$$(od -An -tx1 -N20 "$$p" 2>/dev/null | tr '\n' ' ' | tr -s ' ' | sed 's/^ //;s/ $$//'); \
		magic=$$(printf '%s' "$$hdr" | cut -d' ' -f1-4); \
		eclass=$$(printf '%s' "$$hdr" | cut -d' ' -f5); \
		emach=$$(printf '%s' "$$hdr" | cut -d' ' -f19-20); \
		[ "$$magic" = "7f 45 4c 46" ] || continue; \
		[ "$$eclass" = "02" ] || continue; \
		if [ -n "$(WANT_MACH)" ] && [ "$$emach" != "$(WANT_MACH)" ]; then continue; fi; \
		echo "$$p"; break; \
	done}

.PHONY: all clean clean-proxy

all: fontlab-text-shim.so $(if $(REAL_PANGO),libpango-1.0.so.0,clean-proxy)

clean-proxy:
	@rm -f libpango-1.0.so.0

fontlab-text-shim.so: text-shim.c
	$(CC) $(COMMON_CFLAGS) $(COMMON_LDFLAGS) -o $@ $< $(COMMON_LIBS)

libpango-1.0.so.0: text-shim.c
	@test -n "$(REAL_PANGO)" || { echo "error: matching $(ARCH) system libpango-1.0.so.0 not found" >&2; exit 1; }
	$(CC) -shared -x c /dev/null -Wl,-soname,$(REAL_PANGO) -o .pango-stub.so
	$(CC) $(COMMON_CFLAGS) -DFONTLAB_PANGO_PROXY -Wl,-soname,libpango-1.0.so.0 -Wl,--no-as-needed .pango-stub.so $(COMMON_LDFLAGS) -o $@ $< $(COMMON_LIBS)
	rm -f .pango-stub.so

clean:
	rm -f fontlab-text-shim.so libpango-1.0.so.0 .pango-stub.so
