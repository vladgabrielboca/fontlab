ARCH := $(shell uname -m)
CET_FLAGS := $(if $(filter x86_64,$(ARCH)),-fcf-protection=branch,)

fontlab-text-shim.so: text-shim.c
	$(CC) -O2 -Wall -Wextra $(CET_FLAGS) -shared -fPIC -Wl,--as-needed -Wl,-Bsymbolic-functions -Wl,-z,lazy -s -o $@ $< -ldl

clean:
	rm -f fontlab-text-shim.so
