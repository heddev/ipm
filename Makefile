
CC = gcc
CFLAGS = -ggdb3 -g3 -Wall -Werror -I. 
LIBS = -lpthread -lrt
OBJECTS = ipm.o test.o
PROG = ipm_test

all: $(PROG)

$(PROG): $(OBJECTS) private.h ipm.h
	$(CC) $(CFLAGS) -o $@ $(OBJECTS) $(LIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	@rm -f $(OBJECTS) $(PROG)
	
