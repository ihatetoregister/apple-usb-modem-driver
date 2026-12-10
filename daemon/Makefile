CC      ?= cc
CFLAGS  ?= -O2 -Wall -Wextra -std=c99 -I$(CURDIR)/../third_party/libv90modem/include
LIBDIR  := $(CURDIR)/../third_party/libv90modem
LIB      := $(LIBDIR)/build/libv90modem.a

all: softmodem

$(LIB):
	$(MAKE) -C $(LIBDIR) build/libv90modem.a

softmodem: main.o at.o $(LIB)
	$(CC) $(CFLAGS) -o $@ main.o at.o $(LIB) -lm

main.o: main.c at.h
at.o: at.c at.h

clean:
	rm -f softmodem main.o at.o
	-$(MAKE) -C $(LIBDIR) clean

.PHONY: all clean
