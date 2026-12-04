# sapling: libclang collector for the Sapling schema
#
# LLVM_CONFIG picks the libclang to build against, e.g. make LLVM_CONFIG=llvm-config-18

LLVM_CONFIG	?= llvm-config
CC		?= cc

CFLAGS		+= -std=gnu11 -Wall -O2 -g -Iinclude -Idb $(shell pkg-config --cflags glib-2.0 sqlite3) -I$(shell $(LLVM_CONFIG) --includedir)
LDLIBS		+= $(shell pkg-config --libs glib-2.0 sqlite3) -L$(shell $(LLVM_CONFIG) --libdir) -lclang

OBJS		= sapling.o files.o locations.o preprocessor.o statements.o expressions.o cfg.o srg.o db/sql.o

sapling: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

# The schema is built into the binary
db/schema.h: db/sapling.sql
	cd db && xxd -i -n sapling_sql sapling.sql > schema.h.tmp && mv schema.h.tmp schema.h

db/sql.o: db/schema.h

$(OBJS): include/sapling.h

clean:
	rm -f sapling $(OBJS) db/schema.h

.PHONY: clean
