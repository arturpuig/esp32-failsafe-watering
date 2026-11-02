# Runs the watering logic tests on a PC: make -C host_test
CFLAGS ?= -std=c11 -O1 -g -Wall -Wextra -Werror
SANITIZE = -fsanitize=address,undefined
SRC = ../components/watering_logic/watering_logic.c test_watering_logic.c

test: test_watering_logic
	./test_watering_logic

test_watering_logic: $(SRC) ../components/watering_logic/include/watering_logic.h
	$(CC) $(CFLAGS) $(SANITIZE) -I../components/watering_logic/include $(SRC) -lm -o $@

clean:
	rm -f test_watering_logic

.PHONY: test clean
