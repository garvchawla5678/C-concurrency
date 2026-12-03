CC      = gcc
CFLAGS  = -Wall -Wextra -Wpedantic -std=c11 -g -O2 -pthread
TARGET  = airport-troubles
SRC     = airport-troubles.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^

clean:
	rm -f $(TARGET)
