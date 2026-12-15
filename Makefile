# vmtoolsd-sco — VMware Tools daemon for SCO OpenServer 5.
# Build natively on SCO with stock /usr/gnu/bin/gcc.

CC      = gcc
CFLAGS  = -O2 -Wall
LIBS    = -lsocket -lnsl

vmtoolsd-sco: vmtoolsd-sco.c bdoor.s
	$(CC) $(CFLAGS) vmtoolsd-sco.c bdoor.s -o vmtoolsd-sco $(LIBS)
	-strip vmtoolsd-sco

clean:
	rm -f vmtoolsd-sco

install: vmtoolsd-sco
	install -d /usr/local/sbin
	install -m 755 vmtoolsd-sco /usr/local/sbin/vmtoolsd-sco
	install -d /usr/local/etc/vmtoolsd

.PHONY: clean install
