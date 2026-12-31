ARCH := $(shell uname -m)
CET_FLAGS := $(if $(filter x86_64,$(ARCH)),-fcf-protection=branch,)

fontlab-text-shim.so: text-shim.c
	$(CC) -Os -Wall -Wextra $(CET_FLAGS) -fvisibility=hidden -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-ident -shared -fPIC -Wl,--gc-sections -Wl,--as-needed -Wl,-Bsymbolic-functions -Wl,-z,lazy -s -o $@ $<

clean:
	rm -f fontlab-text-shim.so
