B := build
IMAGE := linux-guest-kernel
VOLUME := linux-guest-work

CC := clang
CFLAGS := -std=gnu17 -O2 -g -Wall -Wextra
CMDLINE := console=ttyAMA0 ignore_loglevel panic=-1

.PHONY: all test kernels clean distclean
all: $(B)/vmm kernels
kernels: $(B)/kernels.stamp

# <kernel>-<mode>: release|debug, rollback|baseline
RUNS := release-rollback release-baseline debug-rollback debug-baseline
.PHONY: $(RUNS)
$(filter %-rollback,$(RUNS)): %-rollback: all
	$(B)/vmm $(B)/$*/Image $(B)/$*/initrd.cpio "$(CMDLINE) rollback=1"
$(filter %-baseline,$(RUNS)): %-baseline: all
	$(B)/vmm $(B)/$*/Image $(B)/$*/initrd.cpio "$(CMDLINE) rollback=0"

# All four runs; full logs go to build/<run>.log.
test: all
	@fail=0; for run in $(RUNS); do \
		echo "== $$run"; \
		$(MAKE) -s $$run > $(B)/$$run.log 2>&1 || fail=1; \
		grep -aE '^(\||rollback o|lockdep|RESULT|vmm:|\[vmm\] [0-9])' $(B)/$$run.log; \
	done; exit $$fail

# Random crashes under every feature toggle; see campaign.py --help. The control runs the
# same trials without the crash, and should recover every time.
.PHONY: campaign control
campaign: all
	./campaign.py
control: all
	./campaign.py --no-crash --out $(B)/control

$(B)/vmm: host/*.c host/*.h abi.h host/entitlements.plist
	@mkdir -p $(B)
	$(CC) $(CFLAGS) host/*.c -framework Hypervisor -o $@
	codesign --force --sign - --entitlements host/entitlements.plist $@

$(B)/kernels.stamp: kernel/* guest/* abi.h
	@mkdir -p $(B)
	docker build -t $(IMAGE) kernel
	docker run --rm -v "$(CURDIR)":/src:ro -v $(VOLUME):/work -v "$(CURDIR)/$(B)":/out \
		$(IMAGE) /src/kernel/build.sh
	touch $@

clean:
	rm -rf $(B)

# Also drops the kernel object cache and the toolchain image.
distclean: clean
	-docker volume rm $(VOLUME)
	-docker image rm $(IMAGE)
