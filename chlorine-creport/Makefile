# chlorine-creport: build/sd/kaihen/contents/0400000000000036/exefs/rtld, an NSO that kaiHEN's LayeredFS serves as
# creport's rtld when it has system program code views. See source/rtld.c.
DEVKITPRO ?= /opt/devkitpro
LIBOUNCE ?= $(DEVKITPRO)/libounce
CHLORINE_VERSION ?= dev
include $(LIBOUNCE)/switch2_cpu.mk
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
OUT := build
SD := $(OUT)/sd/kaihen/contents/0400000000000036/exefs
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIC
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -fvisibility=hidden -ffreestanding -fno-builtin \
    -ffunction-sections -fno-stack-protector -MMD -MP -D__SWITCH__ -D__SWITCH2__ -I$(LIBOUNCE)/include \
    -DCHLORINE_VERSION=\"$(CHLORINE_VERSION)\"

all: $(SD)/rtld

$(OUT):
	mkdir -p $@

$(OUT)/%.o: source/%.c | $(OUT)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(OUT)/%.o: source/%.s | $(OUT)
	$(PREFIX)gcc $(ARCH) -c $< -o $@

# No startup files and no imports: the module relocates itself (rtld.c) and takes only libnx's svc stubs.
$(OUT)/rtld.elf: $(OUT)/crt0.o $(OUT)/rtld.o rtld.ld
	$(PREFIX)gcc $(ARCH) -nostartfiles -nostdlib -shared -Wl,-T,rtld.ld -Wl,--gc-sections -Wl,-z,text \
	    -Wl,-z,defs -Wl,--build-id=sha1 -Wl,--hash-style=sysv -Wl,-Bsymbolic -Wl,--exclude-libs=ALL \
	    $(OUT)/crt0.o $(OUT)/rtld.o -L$(LIBOUNCE)/lib -lounce_core -lgcc -o $@

$(SD)/rtld: $(OUT)/rtld.elf
	mkdir -p $(SD)
	$(DEVKITPRO)/tools/bin/elf2nso $< $@

clean:
	rm -rf $(OUT)

-include $(OUT)/*.d

.PHONY: all clean
