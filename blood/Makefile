BLOOD ?= $(shell command -v blood 2>/dev/null || echo "$(HOME)/.blood/bin/blood")
OUT ?= fontlab

.PHONY: all check test lint clean

all: $(OUT)

.DELETE_ON_ERROR:

$(OUT): Makefile package.blood c/sys.c src/*.blood
	"$(BLOOD)" build --opt=z --lto=full -o "$(OUT)"

check:
	"$(BLOOD)" check

test:
	"$(BLOOD)" check && "$(BLOOD)" test

lint:
	"$(BLOOD)" lint

clean:
	rm -f "$(OUT)"
