# Host tests: plain C programs built with the host compiler.
# Needs Jansson for the host (libjansson-dev, or JANSSON_PREFIX=<prefix>).

CC ?= cc
CFLAGS += -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined
ifdef JANSSON_PREFIX
CFLAGS += -I$(JANSSON_PREFIX)/include
LDLIBS += $(JANSSON_PREFIX)/lib/libjansson.a
else
LDLIBS += -ljansson
endif

BUILD := build

TESTS := update_manifest_test relstream_test foldermanifest_test qrencode_test themefile_test wifiqr_test ndsfwd_test remapips_test titlematch_test

.PHONY: all clean
all: $(addprefix $(BUILD)/,$(TESTS))
	@for t in $^; do ./$$t || exit 1; done

$(BUILD)/update_manifest_test: update_manifest_test.c ../source/fbi/update_manifest.c ../source/fbi/update_manifest.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ update_manifest_test.c ../source/fbi/update_manifest.c $(LDLIBS)

$(BUILD)/relstream_test: relstream_test.c ../source/fbi/relstream.c ../source/fbi/relstream.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ relstream_test.c ../source/fbi/relstream.c

# NSA's patch of the console's HID module (button remapping), against the patch tried on a 2DS.
$(BUILD)/remapips_test: remapips_test.c ../source/fbi/remapips.c ../source/fbi/remapips.h ../source/fbi/remaphook.h data/remap_2ds_test.ips
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ remapips_test.c ../source/fbi/remapips.c

$(BUILD)/foldermanifest_test: foldermanifest_test.c ../source/fbi/foldermanifest.c ../source/fbi/foldermanifest.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ foldermanifest_test.c ../source/fbi/foldermanifest.c

# The QR encoder, checked by reading its codes back with quirc (the camera's decoder).
$(BUILD)/qrencode_test: qrencode_test.c ../source/core/qrencode.c ../source/core/qrencode.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -w -o $@ qrencode_test.c ../source/core/qrencode.c ../source/libs/quirc/*.c -lm

# Themes from the SD card: the reader and writer of their JSON.
$(BUILD)/themefile_test: themefile_test.c ../source/core/themefile.c ../source/core/themefile.h ../source/core/theme.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ themefile_test.c ../source/core/themefile.c $(LDLIBS)

# DS game forwarders: filling the template SRL.
$(BUILD)/ndsfwd_test: ndsfwd_test.c ../source/fbi/ndsfwd.c ../source/fbi/ndsfwd.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ ndsfwd_test.c ../source/fbi/ndsfwd.c

# Two apps with one title ID, told apart from an app and its update.
$(BUILD)/titlematch_test: titlematch_test.c stub/3ds.h ../source/core/data/titlematch.c ../source/core/data/titlematch.h ../source/core/data/smdh.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -Istub -o $@ titlematch_test.c ../source/core/data/titlematch.c

clean:
	rm -rf $(BUILD)

# Wi-Fi networks as QR codes: reading and writing the "WIFI:" text.
$(BUILD)/wifiqr_test: wifiqr_test.c ../source/fbi/wifiqr.c ../source/fbi/wifiqr.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ wifiqr_test.c ../source/fbi/wifiqr.c
