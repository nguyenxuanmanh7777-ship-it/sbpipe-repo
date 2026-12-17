CC      := gcc
CFLAGS  := -O2 -Wall -Wextra -Werror -pthread -std=gnu11
TARGET  := test_sbpipe

.PHONY: all clean

all: $(TARGET)

$(TARGET): test_sbpipe.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(TARGET)
