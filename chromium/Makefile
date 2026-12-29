fontlab-text-shim.so: text-shim.c
	$(CC) -O2 -Wall -Wextra -shared -fPIC -Wl,--as-needed -Wl,-Bsymbolic-functions -Wl,-z,lazy -s -o $@ $< -ldl

clean:
	rm -f fontlab-text-shim.so
