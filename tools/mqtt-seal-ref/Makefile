CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -std=c99
demo: mqtt_seal.c demo_host.c ../../main/monocypher.c
	$(CC) $(CFLAGS) -I../../main -o demo mqtt_seal.c demo_host.c ../../main/monocypher.c
clean:
	rm -f demo
