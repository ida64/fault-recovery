CC := clang
LD := ld.lld
B := build

HOST_CFLAGS := -std=c17 -O2 -g -Wall -Wextra
GUEST_CFLAGS := -target aarch64-none-elf -march=armv8.1-a -std=c17 -O2 -Wall -Wextra \
	-ffreestanding -fno-builtin -fno-pic -fno-stack-protector -I.
GUEST_OBJS := $(B)/boot.o $(B)/services.o $(B)/main.o

.PHONY: all run clean
all: $(B)/vmm $(B)/guest.bin

run: all
	$(B)/vmm $(B)/guest.bin

$(B)/vmm: host/vmm.c abi.h host/entitlements.plist | $(B)
	$(CC) $(HOST_CFLAGS) $< -framework Hypervisor -o $@
	codesign --force --sign - --entitlements host/entitlements.plist $@

$(B)/guest.bin: $(GUEST_OBJS) $(B)/link.ld
	$(LD) -T $(B)/link.ld --oformat binary -o $@ $(GUEST_OBJS)

$(B)/link.ld: guest/link.ld.in abi.h | $(B)
	$(CC) -E -P -x c -I. $< -o $@

$(B)/%.o: guest/%.c guest/services.h abi.h | $(B)
	$(CC) $(GUEST_CFLAGS) -c $< -o $@

$(B)/%.o: guest/%.S abi.h | $(B)
	$(CC) $(GUEST_CFLAGS) -c $< -o $@

$(B):
	mkdir -p $@

clean:
	rm -rf $(B)
