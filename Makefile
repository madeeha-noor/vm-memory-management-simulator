# Makefile for the Virtual-Machine Memory Management simulator
# Build:  make          Run:  make run          Clean:  make clean
CC      = gcc
CFLAGS  = -std=c11 -Wall -Wextra -O2
TARGET  = vm_sim
SRCS    = src/main.c src/guest_vm.c src/host_vmm.c
OBJS    = $(SRCS:.c=.o)

.PHONY: all run clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

# every object depends on the shared header
%.o: %.c src/simulator.h
	$(CC) $(CFLAGS) -c $< -o $@

run: $(TARGET)
	./$(TARGET) -w tests/test_workloads.txt -o results.csv

clean:
	rm -f $(OBJS) $(TARGET) results.csv
