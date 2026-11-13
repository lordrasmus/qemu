# Bare-metal probes for the simulated virtually indexed data cache.
#
#   make CROSS_COMPILE=arm-none-eabi-        build
#   make run QEMU=../../build/qemu-system-arm    run all three, model on
#   make run-nocache QEMU=...                    run all three, model off
#
# With the model on every probe must pass, and with it off every probe
# must fail: they ask for behaviour only a real cache has, so passing
# without the model would mean the probe measures nothing.

CROSS_COMPILE ?= arm-none-eabi-
CC    := $(CROSS_COMPILE)gcc
LD    := $(CROSS_COMPILE)ld
OCOPY := $(CROSS_COMPILE)objcopy
QEMU  ?= qemu-system-arm

CFLAGS  := -O1 -marm -march=armv5te -mfloat-abi=soft -ffreestanding \
	   -fno-stack-protector -fno-builtin -Wall
LDFLAGS := --no-warn-rwx-segments -z noexecstack
QFLAGS := -M versatilepb -m 128 -nographic -no-reboot
CPU_ON  := arm926,vivt-cache=on
CPU_OFF := arm926

PROBES := probe1-aliasing probe2-geometry probe3-maintenance
BINS   := $(addsuffix .bin,$(PROBES))

all: $(BINS)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

start.o: start.S
	$(CC) $(CFLAGS) -c -o $@ $<

%.elf: start.o %.o link.ld
	$(LD) $(LDFLAGS) -T link.ld -o $@ start.o $*.o

%.bin: %.elf
	$(OCOPY) -O binary $< $@

run: $(BINS)
	@for p in $(PROBES); do \
		echo "--- $$p, model on"; \
		timeout 15 $(QEMU) $(QFLAGS) -cpu $(CPU_ON) -kernel $$p.bin \
		  2>&1 | awk '/probe/{n++} n<2' | grep -E 'FAIL|RESULT'; \
	done

run-nocache: $(BINS)
	@for p in $(PROBES); do \
		echo "--- $$p, model off"; \
		timeout 15 $(QEMU) $(QFLAGS) -cpu $(CPU_OFF) -kernel $$p.bin \
		  2>&1 | awk '/probe/{n++} n<2' | grep -E 'RESULT'; \
	done

clean:
	rm -f *.o *.elf *.bin

.PHONY: all run run-nocache clean
