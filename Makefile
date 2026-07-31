APP = kbtcp
SRCS = main.c

PKGCONF ?= pkg-config

CFLAGS += -O3 -g -Wall -Wextra $(shell $(PKGCONF) --cflags libdpdk)
LDFLAGS += $(shell $(PKGCONF) --libs libdpdk)

all: $(APP)

$(APP): $(SRCS)
	$(CC) $(CFLAGS) $(SRCS) -o $(APP) $(LDFLAGS)

clean:
	rm -f $(APP)

.PHONY: all clean