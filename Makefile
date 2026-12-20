# GNU-Linux top-level Makefile
KDIR ?= /lib/modules/$(shell uname -r)/build
MODULES := src/gnuai-core src/gnuai-neuron src/gnuai-orch src/gnuai-db src/gnuai-fs

all: modules userspace

modules:
	@$(MAKE) -C src/gnuai-core KDIR=$(KDIR) || exit 1
	@for m in src/gnuai-neuron src/gnuai-orch src/gnuai-db src/gnuai-fs; do \
		$(MAKE) -C $$m KDIR=$(KDIR) \
		KBUILD_EXTRA_SYMBOLS=$(CURDIR)/src/gnuai-core/Module.symvers || exit 1; \
	done

userspace:
	$(MAKE) -C src/user

check: userspace
	sh tests/run-tests.sh

clean:
	@for m in $(MODULES); do $(MAKE) -C $$m KDIR=$(KDIR) clean; done
	$(MAKE) -C src/user clean

.PHONY: all modules userspace check clean
