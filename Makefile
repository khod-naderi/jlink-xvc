CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-unused-parameter
LDLIBS  ?= -ljaylink

# Drop -DHAVE_JAYLINK_STRERROR if your libjaylink has no jaylink_strerror().
DEFS    ?= -DHAVE_JAYLINK_STRERROR

TARGET  := jlink_xvc
SRC     := src/jlink_xvc.c

.PHONY: all clean install

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(DEFS) $(SRC) -o $@ $(LDLIBS)

install: $(TARGET)
	install -Dm755 $(TARGET) /usr/local/bin/$(TARGET)
	install -Dm644 udev/99-jlink.rules /etc/udev/rules.d/99-jlink.rules
	@echo "Installed. Replug the J-Link for the udev rule to take effect."

clean:
	rm -f $(TARGET)
	rm -f build.log