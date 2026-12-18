VERSION := 0.1.3
PYTHON  ?= python3

.PHONY: all dist clean

all:
	$(MAKE) -C uac2_bridge nx_release

dist: all
	$(PYTHON) tools/package.py $(VERSION)

clean:
	$(MAKE) -C uac2_bridge clean
	rm -rf dist
