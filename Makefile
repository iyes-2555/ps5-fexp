ifdef PS5_PAYLOAD_SDK
    include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
else
    $(error PS5_PAYLOAD_SDK is undefined)
endif

CFLAGS := -Wall -O2
# Uncomment to allow writes anywhere on the console (dangerous):
# CFLAGS += -DALLOW_ALL_WRITES

ELF := ps5-fileexplorer.elf

all: $(ELF)

$(ELF): main.c
	$(CC) $(CFLAGS) $^ -o $@

clean:
	rm -f $(ELF)
