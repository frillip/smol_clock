# The ESP's image after an OTA update: rollback decisions on the host. Run: make
CC ?= gcc
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS ?= -std=c99 -O1 -g -Wall -Wextra $(SAN)
SRC := ../../src

test: test_app_image
	./test_app_image

test_app_image: test_app_image.c $(SRC)/net/app_image_logic.c $(SRC)/net/app_image_logic.h
	$(CC) $(CFLAGS) -o $@ test_app_image.c $(SRC)/net/app_image_logic.c

clean:
	rm -f test_app_image

.PHONY: test clean
