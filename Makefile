CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
PREFIX ?= /usr/local
EXEEXT ?=

programs := qmac$(EXEEXT) qlink$(EXEEXT)

.PHONY: all clean install
all: $(programs)

qmac_sources := $(addprefix assembler/,cbuf.c cpy.c cross.c gen.c hdr.c lex.c main.c ops.c opt.c parse.c pass.c qmac.c scan.c sym.c)
qmac_objects := $(qmac_sources:.c=.o)
qmac_headers := $(wildcard assembler/*.h) includes/filename.h

qmac$(EXEEXT): $(qmac_objects)
	$(CC) $(LDFLAGS) -o $@ $(qmac_objects) $(LDLIBS)

assembler/%.o: assembler/%.c $(qmac_headers)
	$(CC) $(CPPFLAGS) -Iassembler -DXTC68 -DHOST_LITTLE_ENDIAN -DMINIX -DLABELDIFF -DUSELINE -std=c11 -D_POSIX_C_SOURCE=200809L $(CFLAGS) -c -o $@ $<

qlink$(EXEEXT): linker/qlink.c includes/filename.h
	$(CC) $(CPPFLAGS) -std=c11 $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

install: all
	install -d "$(PREFIX)/bin"
	install -m 755 $(programs) "$(PREFIX)/bin"

clean:
	$(RM) $(programs) $(qmac_objects)
